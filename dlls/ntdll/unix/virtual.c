/*
 * Win32 virtual memory functions
 *
 * Copyright 1997, 2002, 2020 Alexandre Julliard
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

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#if defined(__linux__) && defined(__x86_64__)
# include <immintrin.h>
#endif
#ifdef HAVE_SYS_SYSINFO_H
# include <sys/sysinfo.h>
#endif
#ifdef HAVE_SYS_SYSCALL_H
# include <sys/syscall.h>
#endif
#ifdef HAVE_SYS_SYSCTL_H
# include <sys/sysctl.h>
#endif
#ifdef HAVE_SYS_PARAM_H
# include <sys/param.h>
#endif
#ifdef HAVE_SYS_QUEUE_H
# include <sys/queue.h>
#endif
#ifdef HAVE_SYS_USER_H
# include <sys/user.h>
#endif
#ifdef HAVE_LIBPROCSTAT_H
# include <libprocstat.h>
#endif
#include <unistd.h>
#include <dlfcn.h>
#ifdef HAVE_VALGRIND_VALGRIND_H
# include <valgrind/valgrind.h>
#endif
#if defined(__APPLE__)
#define host_page_size mac_host_page_size
# include <mach/mach_init.h>
# include <mach/mach_vm.h>
# include <mach/task.h>
# include <mach/thread_state.h>
# include <mach/vm_map.h>
#undef host_page_size
#endif

#if defined(HAVE_LINUX_USERFAULTFD_H) && defined(HAVE_LINUX_FS_H) && !defined(__ANDROID__)
# include <linux/userfaultfd.h>
# include <linux/fs.h>
#if defined(UFFD_FEATURE_WP_ASYNC) && defined(PM_SCAN_WP_MATCHING)
#define USE_UFFD_WRITEWATCH
#endif
#endif

#include "ntstatus.h"
#include "windef.h"
#include "winnt.h"
#include "winternl.h"
#include "ddk/wdm.h"
#include "wine/list.h"
#include "wine/gameos_memory.h"
#include "wine/rbtree.h"
#include "unix_private.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(virtual);
WINE_DECLARE_DEBUG_CHANNEL(module);
WINE_DECLARE_DEBUG_CHANNEL(mem_areas);

struct preload_info
{
    void  *addr;
    size_t size;
};

struct builtin_module
{
    struct list  entry;
    unsigned int refcount;
    void        *handle;
    void        *module;
    char        *unix_path;
    void        *unix_handle;
};

static struct list builtin_modules = LIST_INIT( builtin_modules );

struct file_view
{
    struct wine_rb_entry entry;  /* entry in global view tree */
    void         *base;          /* base address */
    size_t        size;          /* size in bytes */
    unsigned int  protect;       /* protection for all pages at allocation time and SEC_* flags */
    /* Cached result of the last fill_basic_memory_info() page table walk over this view.
     * Star Citizen profiles every Wwise allocation, which drives VirtualQuery thousands of
     * times a second and makes the get_vprot_range_size() scan a bottleneck. */
    char              *query_run_start;  /* first page of the cached uniform protection run */
    char              *query_run_end;    /* end of that run, NULL when the cache is empty */
    unsigned long long query_run_gen;    /* value of vprot_gen when the run was computed */
    UINT64             query_run_layout; /* layout journal position for the same run */
    BYTE               query_run_vprot;  /* protection byte shared by every page in the run */
    BOOL               has_phys_frames;
    BOOL               gameos_write_watch;
};

#define SYMBOLIC_LINK_QUERY 0x0001

/* per-page protection flags */
#define VPROT_READ       0x01
#define VPROT_WRITE      0x02
#define VPROT_EXEC       0x04
#define VPROT_WRITECOPY  0x08
#define VPROT_GUARD      0x10
#define VPROT_COMMITTED  0x20
#define VPROT_WRITEWATCH 0x40
/* per-mapping protection flags */
#define VPROT_ARM64EC          0x0100  /* view may contain ARM64EC code */
#define VPROT_SYSTEM           0x0200  /* system view (underlying mmap not under our control) */
#define VPROT_PLACEHOLDER      0x0400
#define VPROT_FREE_PLACEHOLDER 0x0800
#define VPROT_PHYSICAL         0x1000

/* Conversion from VPROT_* to Win32 flags */
static const BYTE VIRTUAL_Win32Flags[16] =
{
    PAGE_NOACCESS,              /* 0 */
    PAGE_READONLY,              /* READ */
    PAGE_READWRITE,             /* WRITE */
    PAGE_READWRITE,             /* READ | WRITE */
    PAGE_EXECUTE,               /* EXEC */
    PAGE_EXECUTE_READ,          /* READ | EXEC */
    PAGE_EXECUTE_READWRITE,     /* WRITE | EXEC */
    PAGE_EXECUTE_READWRITE,     /* READ | WRITE | EXEC */
    PAGE_WRITECOPY,             /* WRITECOPY */
    PAGE_WRITECOPY,             /* READ | WRITECOPY */
    PAGE_WRITECOPY,             /* WRITE | WRITECOPY */
    PAGE_WRITECOPY,             /* READ | WRITE | WRITECOPY */
    PAGE_EXECUTE_WRITECOPY,     /* EXEC | WRITECOPY */
    PAGE_EXECUTE_WRITECOPY,     /* READ | EXEC | WRITECOPY */
    PAGE_EXECUTE_WRITECOPY,     /* WRITE | EXEC | WRITECOPY */
    PAGE_EXECUTE_WRITECOPY      /* READ | WRITE | EXEC | WRITECOPY */
};

static struct wine_rb_tree views_tree;
static pthread_mutex_t virtual_mutex;
pthread_key_t thread_data_key = 0;

static const UINT page_shift = 12;
static const UINT_PTR page_mask = 0xfff;
static const UINT_PTR granularity_mask = 0xffff;

#ifdef __aarch64__
static UINT_PTR host_page_size;
static UINT_PTR host_page_mask;
#else
static const UINT_PTR host_page_size = 0x1000;
static const UINT_PTR host_page_mask = 0xfff;
#endif

/* Note: these are Windows limits, you cannot change them. */
static void *dos_space_start     = (void *)0x10000;         /* start of available DOS space (between 0 and 64K) */
static void *address_space_start = (void *)0x10000;
#ifdef _WIN64
static void *address_space_limit = (void *)0x7fffffff0000;  /* top of the total available address space */
static void *user_space_limit    = (void *)0x7fffffff0000;  /* top of the user address space */
static void *working_set_limit   = (void *)0x7fffffff0000;  /* top of the current working set */
#else
static void *address_space_limit = (void *)0xc0000000;
static void *user_space_limit    = (void *)0x7fff0000;
static void *working_set_limit   = (void *)0x7fff0000;
#endif

static void *host_addr_space_limit;  /* top of the host virtual address space */
static ULONG_PTR top_down_wow_offset;  /* offset for top-down randomization in wow64 */

static struct file_view *arm64ec_view;

ULONG_PTR user_space_wow_limit = 0;
struct _KUSER_SHARED_DATA *user_shared_data = (void *)0x7ffe0000;

/* TEB allocation blocks */
static void *teb_block;
static void **next_free_teb;
static int teb_block_pos;
static size_t teb_block_size;
static struct list teb_list = LIST_INIT( teb_list );

#define ROUND_ADDR(addr,mask) ((void *)((UINT_PTR)(addr) & ~(UINT_PTR)(mask)))
#define ROUND_SIZE(addr,size,mask) (((SIZE_T)(size) + ((UINT_PTR)(addr) & (mask)) + (mask)) & ~(UINT_PTR)(mask))

#define VIRTUAL_DEBUG_DUMP_VIEW(view) do { if (TRACE_ON(virtual)) dump_view(view); } while (0)

#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif

#undef MAP_FIXED_NOREPLACE
#ifndef MAP_FIXED_NOREPLACE
# ifdef linux
#  define MAP_FIXED_NOREPLACE 0x100000
# elif defined MAP_TRYFIXED
#  define MAP_FIXED_NOREPLACE MAP_TRYFIXED
# else
#  define MAP_FIXED_NOREPLACE 0
# endif
#endif

#ifdef _WIN64  /* on 64-bit the page protection bytes use a 2-level table */
static const size_t pages_vprot_shift = 20;
static const size_t pages_vprot_mask = (1 << 20) - 1;
static size_t pages_vprot_size;
static BYTE **pages_vprot;
#else  /* on 32-bit we use a simple array with one byte per page */
static BYTE *pages_vprot;
#endif

static int use_kernel_writewatch;
#ifdef USE_UFFD_WRITEWATCH
static int uffd_fd, pagemap_fd;
#endif

static struct file_view *view_block_start, *view_block_end, *next_free_view;
static const size_t view_block_size = 0x100000;
static BOOL force_exec_prot;  /* whether to force PROT_EXEC on all PROT_READ mmaps */
static BOOL write_exec_disallowed;  /* whether PROT_WRITE | PROT_EXEC is disallowed by the OS */
static BOOL enable_write_exceptions;  /* raise exception on writes to executable memory */

static UINT_PTR *mem_areas;
static const UINT_PTR initial_mem_areas[] = { 0, ~(UINT_PTR)0 };
static unsigned int mem_areas_size = 0x1000 << sizeof(void*);
static unsigned int mem_areas_count = ARRAY_SIZE(initial_mem_areas);

enum area_state
{
    AREA_FREE,      /* free (but may have been allocated by host) */
    AREA_RESERVED,  /* reserved, available for allocations */
    AREA_BLOCKED,   /* reserved, but blocked for allocations */
    AREA_ALLOCATED, /* reserved and allocated to a view */
};

/* reserved area allocation ranges */
struct alloc_range
{
    void *start;
    void *end;
};

#ifdef _WIN64
static struct alloc_range low_range  = { (void *)0x10000, (void *)0x200000000 };
static struct alloc_range high_range = { (void *)0x7ff600000000, (void *)0x7ff600000000 };
#else
static struct alloc_range low_range  = { (void *)0x10000, (void *)0x40000000 };
static struct alloc_range high_range = { (void *)0x7f000000, (void *)0x7fff0000 };
#endif


static inline BOOL is_beyond_limit( const void *addr, size_t size, const void *limit )
{
    return (addr >= limit || (const char *)addr + size > (const char *)limit);
}

static inline BOOL is_vprot_exec_write( BYTE vprot )
{
    return (vprot & VPROT_EXEC) && (vprot & (VPROT_WRITE | VPROT_WRITECOPY));
}

static inline BOOL needs_force_exec( const void *addr )
{
    return force_exec_prot && (UINT_PTR)addr <= limit_4g - 1;
}

/* check if a write or exec fault can be caused by write+exec being disallowed */
static inline BOOL is_write_exec_fault( const void *addr, BYTE vprot )
{
    if (!write_exec_disallowed) return FALSE;
    if (!(vprot & (VPROT_WRITE | VPROT_WRITECOPY))) return FALSE;  /* not writable */
    if (vprot & VPROT_EXEC) return TRUE;  /* explicit exec */
    return needs_force_exec( addr ) && (vprot & VPROT_READ); /* forced exec */
}

/* mmap() anonymous memory at a fixed address */
void *anon_mmap_fixed( void *start, size_t size, int prot, int flags )
{
    assert( !((UINT_PTR)start & host_page_mask) );
    assert( !(size & host_page_mask) );

    return mmap( start, size, prot, MAP_PRIVATE | MAP_ANON | MAP_FIXED | flags, -1, 0 );
}

/* allocate anonymous mmap() memory at any address */
void *anon_mmap_alloc( size_t size, int prot )
{
    assert( !(size & host_page_mask) );

    return mmap( NULL, size, prot, MAP_PRIVATE | MAP_ANON, -1, 0 );
}

static inline UINT_PTR make_mem_area( void *base, enum area_state state )
{
    return (UINT_PTR)base | state;
}

static inline void *mem_area_base( unsigned int pos )
{
    return (void *)(mem_areas[pos] & ~(UINT_PTR)0xff);
}

static inline void *mem_area_end( unsigned int pos )
{
    return mem_area_base( pos + 1 );
}

static inline enum area_state mem_area_state( unsigned int pos )
{
    return mem_areas[pos] & 0xff;
}

/* find the mem area containing the address */
static unsigned int find_mem_area( void *addr )
{
    int min = 0, max = mem_areas_count - 1;
    while (min <= max)
    {
        int pos = (min + max) / 2;
        if (mem_area_base( pos ) > addr) max = pos - 1;
        else if (mem_area_base( pos ) < addr) min = pos + 1;
        else return pos;
    }
    return max;
}

/* helper for set_mem_area_state */
static void move_mem_areas( unsigned int dst, unsigned int src )
{
    int diff = dst - src;

    assert( mem_areas_count + diff <= mem_areas_size );
    if (!diff) return;
    memmove( &mem_areas[dst], &mem_areas[src], (mem_areas_count - src) * sizeof(mem_areas[0]) );
    mem_areas_count += diff;
}

/* set the mem area state for the specified address range */
static void set_mem_area_state( void *addr, SIZE_T size, enum area_state state )
{
    void *end = (char *)addr + size;
    unsigned int start_pos, end_pos;

    assert( !((UINT_PTR)addr & granularity_mask) );
    assert( !(size & granularity_mask) );
    if (!end) end = (void *)~granularity_mask;  /* avoid wrap-around */

    start_pos = end_pos = find_mem_area( addr );
    while (end >= mem_area_base( end_pos + 1 )) end_pos++;

    if (mem_area_state( start_pos ) == state)
    {
        if (start_pos == end_pos) return;  /* nothing to do */
        addr = mem_area_base( start_pos );
    }
    else if (start_pos && mem_area_state( start_pos - 1 ) == state)
    {
        if (addr == mem_area_base( start_pos )) addr = mem_area_base( --start_pos );  /* merge with prev */
    }
    if (mem_area_state( end_pos ) == state) end = mem_area_base( ++end_pos );  /* merge with next */
    if (addr == mem_area_base( start_pos )) start_pos--;  /* reuse prev */

    move_mem_areas( start_pos + 2, end_pos );
    mem_areas[start_pos + 1] = make_mem_area( addr, state );
    mem_areas[start_pos + 2] = make_mem_area( end, mem_area_state( start_pos + 2 ) );
}

static void dump_mem_areas(void)
{
    static const char *states[] = { "free", "reserved", "blocked", "allocated" };

    TRACE_(mem_areas)( "%u memory areas:\n", mem_areas_count );
    for (UINT i = 0; i < mem_areas_count - 1; i++)
        TRACE_(mem_areas)( "    %p-%p: %s\n",
                           mem_area_base( i ), mem_area_base( i + 1 ), states[mem_area_state(i)] );
}

#ifdef USE_UFFD_WRITEWATCH
/* A descriptor mirror and placed buffers may observe the same private
 * pages at different times. Record destructive resets independently of
 * the ordinary watch consumer. Hash collisions only enlarge the next read.
 * Unobserved regions do not need a serial or an atomic update. */
static UINT64 private_serial, private_all;
static UINT64 private_resets[65536];

static inline UINT64 *private_region( UINT_PTR page )
{
    return &private_resets[(page ^ (page >> 16)) % ARRAY_SIZE(private_resets)];
}

static void private_reset_stamp( UINT64 *stamp )
{
    UINT64 old = __atomic_load_n( stamp, __ATOMIC_RELAXED );
    UINT64 serial = __atomic_add_fetch( &private_serial, 1, __ATOMIC_SEQ_CST );

    while (old < serial && !__atomic_compare_exchange_n( stamp, &old, serial, FALSE,
            __ATOMIC_RELEASE, __ATOMIC_RELAXED )) {}
}

static void private_note_reset( UINT_PTR start, UINT_PTR end )
{
    UINT_PTR i;

    if (!__atomic_load_n( &private_serial, __ATOMIC_ACQUIRE ) || end <= start) return;
    if (end - start > (256u << 20))
    {
        private_reset_stamp( &private_all );
        return;
    }
    for (i = start >> 16; i <= (end - 1) >> 16; ++i)
    {
        UINT64 *stamp = private_region( i );
        if (__atomic_load_n( stamp, __ATOMIC_RELAXED )) private_reset_stamp( stamp );
    }
}

static void kernel_writewatch_init(void)
{
    struct uffdio_api uffdio_api;

    uffd_fd = syscall( __NR_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY );
    if (uffd_fd == -1) return;

    uffdio_api.api = UFFD_API;
    uffdio_api.features = UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED
#ifdef UFFD_FEATURE_WP_HUGETLBFS_SHMEM
                          | UFFD_FEATURE_WP_HUGETLBFS_SHMEM
#endif
                          ;
    if (ioctl( uffd_fd, UFFDIO_API, &uffdio_api ) || uffdio_api.api != UFFD_API)
    {
        close( uffd_fd );
        return;
    }
    pagemap_fd = open( "/proc/self/pagemap", O_CLOEXEC | O_RDONLY );
    if (pagemap_fd == -1)
    {
        ERR( "Error opening /proc/self/pagemap.\n" );
        close( uffd_fd );
        return;
    }
    use_kernel_writewatch = 1;
    TRACE( "Using kernel write watches.\n" );
}

static void kernel_writewatch_reset( void *start, SIZE_T len )
{
    struct pm_scan_arg arg = { 0 };

    len = ROUND_SIZE( start, len, host_page_mask );
    start = (char *)ROUND_ADDR( start, host_page_mask );

    arg.size = sizeof(arg);
    arg.start = (UINT_PTR)start;
    arg.end = arg.start + len;
    private_note_reset( arg.start, arg.end );
    arg.flags = PM_SCAN_WP_MATCHING;
    arg.category_mask = PAGE_IS_WRITTEN;
    arg.return_mask = PAGE_IS_WRITTEN;
    if (ioctl( pagemap_fd, PAGEMAP_SCAN, &arg ) < 0)
        ERR( "ioctl(PAGEMAP_SCAN) failed, err %s.\n", strerror(errno) );
}

static BOOL kernel_writewatch_register_range( struct file_view *view, void *base, size_t size, BOOL initially_clean )
{
    struct uffdio_register uffdio_register;
    struct uffdio_writeprotect wp;

    if (!(view->protect & VPROT_WRITEWATCH) || !use_kernel_writewatch) return FALSE;

    size = ROUND_SIZE( base, size, host_page_mask );
    base = (char *)ROUND_ADDR( base, host_page_mask );

    /* Transparent huge pages will result in larger areas reported as dirty. */
    madvise( base, size, MADV_NOHUGEPAGE );

    uffdio_register.range.start = (UINT_PTR)base;
    uffdio_register.range.len = size;
    uffdio_register.mode = UFFDIO_REGISTER_MODE_WP;
    if (ioctl( uffd_fd, UFFDIO_REGISTER, &uffdio_register ) == -1)
    {
        ERR( "ioctl( UFFDIO_REGISTER ) failed, %s.\n", strerror(errno) );
        return FALSE;
    }

    if (!(uffdio_register.ioctls & (1ull << _UFFDIO_WRITEPROTECT)))
    {
        ERR( "uffdio_register.ioctls %s.\n", wine_dbgstr_longlong(uffdio_register.ioctls) );
        ioctl( uffd_fd, UFFDIO_UNREGISTER, &uffdio_register.range );
        return FALSE;
    }
    /* A physical remap replaces the contents even if the title never writes this VA.
     * Leave it unprotected so the next scan reports it and rearms the watch. */
    if (!initially_clean) return TRUE;
    wp.range.start = (UINT_PTR)base;
    wp.range.len = size;
    private_note_reset( (UINT_PTR)base, (UINT_PTR)base + size );
    wp.mode = UFFDIO_WRITEPROTECT_MODE_WP;

    if (ioctl( uffd_fd, UFFDIO_WRITEPROTECT, &wp ) == -1)
    {
        ERR( "ioctl( UFFDIO_WRITEPROTECT ) failed, %s.\n", strerror(errno) );
        return FALSE;
    }
    return TRUE;
}

/* A host remap may replace a subset of a watched view. Register only missing
 * intervals, leaving existing dirty information intact for overlapping mirrors. */
static BOOL gameos_repair_write_watch( struct file_view *view, const void *base, const void *end )
{
    struct page_region regions[16];
    struct pm_scan_arg arg = { .size = sizeof(arg), .vec = (UINT_PTR)regions, .vec_len = ARRAY_SIZE(regions),
        .category_mask = PAGE_IS_WPALLOWED, .category_inverted = PAGE_IS_WPALLOWED,
        .return_mask = PAGE_IS_WPALLOWED };
    int i, count;

    arg.start = (UINT_PTR)base;
    arg.end = (UINT_PTR)end;
    while (arg.start < arg.end)
    {
        if ((count = ioctl( pagemap_fd, PAGEMAP_SCAN, &arg )) < 0) return FALSE;
        for (i = 0; i < count; ++i)
            if (!kernel_writewatch_register_range( view, (void *)(UINT_PTR)regions[i].start,
                    regions[i].end - regions[i].start, FALSE )) return FALSE;
        if (arg.walk_end <= arg.start) return FALSE;
        arg.start = arg.walk_end;
    }
    return TRUE;
}

static NTSTATUS kernel_get_write_watches( void *base, SIZE_T size, void **buffer, ULONG_PTR *count, BOOL reset )
{
    struct pm_scan_arg arg = { 0 };
    struct page_region rgns[256];
    SIZE_T buffer_len = *count;
    char *addr, *next_addr;
    int rgn_count, i;
    size_t end, granularity = host_page_size / page_size;

    assert( !(size & page_mask) );

    end = (size_t)((char *)base + size);
    size = ROUND_SIZE( base, size, host_page_mask );
    addr = (char *)ROUND_ADDR( base, host_page_mask );

    arg.size = sizeof(arg);
    arg.vec = (ULONG_PTR)rgns;
    arg.vec_len = ARRAY_SIZE(rgns);
    if (reset) arg.flags |= PM_SCAN_WP_MATCHING;
    arg.flags |= PM_SCAN_CHECK_WPASYNC;
    arg.category_mask = PAGE_IS_WRITTEN;
    arg.return_mask = PAGE_IS_WRITTEN;

    *count = 0;
    while (1)
    {
        arg.start = (UINT_PTR)addr;
        arg.end = arg.start + size;
        arg.max_pages = (buffer_len + granularity - 1) / granularity;

        if ((rgn_count = ioctl( pagemap_fd, PAGEMAP_SCAN, &arg )) < 0)
        {
            if (reset) private_note_reset( arg.start, arg.end );
            WARN( "ioctl( PAGEMAP_SCAN ) failed for %p-%p, error %s.\n", addr, (void *)(UINT_PTR)arg.end,
                  strerror(errno) );
            return STATUS_UNSUCCESSFUL;
        }
        if (!rgn_count) break;

        assert( rgn_count <= ARRAY_SIZE(rgns) );
        for (i = 0; i < rgn_count; ++i)
        {
            size_t c_addr = max( rgns[i].start, (size_t)base );

            if (reset) private_note_reset( rgns[i].start, rgns[i].end );
            rgns[i].end = min( rgns[i].end, end );
            assert( rgns[i].categories == PAGE_IS_WRITTEN );
            while (buffer_len && c_addr < rgns[i].end)
            {
                buffer[(*count)++] = (void *)c_addr;
                --buffer_len;
                c_addr += page_size;
            }
            if (!buffer_len) break;
        }
        if (!buffer_len || rgn_count < arg.vec_len) break;
        next_addr = (char *)(ULONG_PTR)arg.walk_end;
        assert( size >= next_addr - addr );
        if (!(size -= next_addr - addr)) break;
        addr = next_addr;
    }
    return STATUS_SUCCESS;
}
#else
static inline void private_note_reset( UINT_PTR start, UINT_PTR end )
{
}

static void kernel_writewatch_init(void)
{
}

static void kernel_writewatch_reset( void *start, SIZE_T len )
{
}

static void kernel_writewatch_register_range( struct file_view *view, void *base, size_t size, BOOL initially_clean )
{
}

static NTSTATUS kernel_get_write_watches( void *base, SIZE_T size, void **buffer, ULONG_PTR *count, BOOL reset )
{
    assert( 0 );
    return STATUS_NOT_SUPPORTED;
}
#endif

static void mem_area_add_view( struct file_view *view )
{
    size_t size = ROUND_SIZE( view->base, view->size, granularity_mask );
    void *base = ROUND_ADDR( view->base, granularity_mask );
    void *end = (char *)base + size;
    unsigned int area = find_mem_area( base );

    if (mem_area_end( area ) >= end && mem_area_state( area ) == AREA_FREE) return;
    set_mem_area_state( base, size, AREA_ALLOCATED );
}

static void mem_area_remove_view( struct file_view *view )
{
    struct file_view *prev, *next;
    void *base = ROUND_ADDR( view->base, granularity_mask );
    void *end = (char *)base + ROUND_SIZE( view->base, view->size, granularity_mask );
    unsigned int area = find_mem_area( base );

    if (mem_area_state( area ) == AREA_FREE) return;

    if ((prev = RB_ENTRY_VALUE( rb_prev( &view->entry ), struct file_view, entry )))
    {
        void *prev_base = ROUND_ADDR( prev->base, granularity_mask );
        void *prev_end = (char *)prev_base + ROUND_SIZE( prev->base, prev->size, granularity_mask );
        if (prev_end > base) base = prev_end;
    }
    if ((next = RB_ENTRY_VALUE( rb_next( &view->entry ), struct file_view, entry )))
    {
        void *next_base = ROUND_ADDR( next->base, granularity_mask );
        if (next_base < end) end = next_base;
    }
    if (base < end) set_mem_area_state( base, (char *)end - (char *)base, AREA_RESERVED );
}

static void *anon_mmap_tryfixed( void *start, size_t size, int prot, int flags )
{
    void *ptr;

#if defined(__FreeBSD__) || defined(__FreeBSD_kernel__)
    ptr = mmap( start, size, prot, MAP_FIXED | MAP_EXCL | MAP_PRIVATE | MAP_ANON | flags, -1, 0 );
    if (ptr == MAP_FAILED && errno == EINVAL) errno = EEXIST;
#elif defined(__APPLE__)
    mach_vm_address_t result = (mach_vm_address_t)start;
    kern_return_t ret = mach_vm_map( mach_task_self(), &result, size, 0, VM_FLAGS_FIXED,
                                     MEMORY_OBJECT_NULL, 0, 0, prot, VM_PROT_ALL, VM_INHERIT_COPY );

    if (!ret)
    {
        if ((ptr = anon_mmap_fixed( start, size, prot, flags )) == MAP_FAILED)
            mach_vm_deallocate( mach_task_self(), result, size );
    }
    else
    {
        errno = (ret == KERN_NO_SPACE ? EEXIST : ENOMEM);
        ptr = MAP_FAILED;
    }
#else
    ptr = mmap( start, size, prot, MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANON | flags, -1, 0 );
#endif
    if (ptr != MAP_FAILED && ptr != start)
    {
        munmap( ptr, size );
        ptr = MAP_FAILED;
        errno = EEXIST;
    }
    return ptr;
}

static void reserve_area( void *addr, void *end )
{
    /* use a larger alignment for 64-bit space, we don't need to reserve every single block */
    size_t align_mask = ((ULONGLONG)(UINT_PTR)addr >> 32) ? 0xffffff : granularity_mask;
#ifdef __APPLE__
    mach_vm_address_t address = (mach_vm_address_t)addr;
    mach_vm_address_t end_address = (mach_vm_address_t)end;

    while (address < end_address)
    {
        mach_vm_address_t hole_address = address;
        size_t hole_size;
        kern_return_t ret;
        mach_vm_size_t size;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t dummy_object_name = MACH_PORT_NULL;

        /* find the mapped region at or above the current address. */
        ret = mach_vm_region(mach_task_self(), &address, &size, VM_REGION_BASIC_INFO_64,
                             (vm_region_info_t)&info, &count, &dummy_object_name);
        if (ret != KERN_SUCCESS)
        {
            address = end_address;
            size = 0;
        }

        if (end_address < address)
            address = end_address;

        if (hole_address < address && (hole_size = (address - hole_address) & ~align_mask))
        {
            /* found a hole, attempt to reserve it. */
            mach_vm_address_t alloc_address = hole_address;

            ret = mach_vm_map( mach_task_self(), &alloc_address, hole_size, 0, VM_FLAGS_FIXED,
                               MEMORY_OBJECT_NULL, 0, 0, PROT_NONE, VM_PROT_ALL, VM_INHERIT_COPY );
            if (!ret) set_mem_area_state( (void*)hole_address, hole_size, AREA_RESERVED );
            else if (ret == KERN_NO_SPACE)
            {
                /* something filled (part of) the hole before we could.
                   go back and look again. */
                address = hole_address;
                continue;
            }
        }
        address = (address + size + align_mask) & ~align_mask;
    }
#else
    size_t size = (char *)end - (char *)addr;

    if (!size) return;
    if (addr >= host_addr_space_limit) return;

    if (anon_mmap_tryfixed( addr, size, PROT_NONE, MAP_NORESERVE ) != MAP_FAILED)
    {
        set_mem_area_state( addr, size, AREA_RESERVED );
        return;
    }
    size = (size / 2) & ~align_mask;
    if (size)
    {
        reserve_area( addr, (char *)addr + size );
        reserve_area( (char *)addr + size, end );
    }
#endif /* __APPLE__ */
}

/***********************************************************************
 *           get_wow_user_space_limit
 */
static ULONG_PTR get_wow_user_space_limit(void)
{
#ifdef _WIN64
    return user_space_wow_limit & ~granularity_mask;
#endif
    return (ULONG_PTR)user_space_limit;
}


/***********************************************************************
 *           add_builtin_module
 */
static void add_builtin_module( void *module, void *handle )
{
    struct builtin_module *builtin;

    if (!(builtin = malloc( sizeof(*builtin) ))) return;
    builtin->handle      = handle;
    builtin->module      = module;
    builtin->refcount    = 1;
    builtin->unix_path   = NULL;
    builtin->unix_handle = NULL;
    list_add_tail( &builtin_modules, &builtin->entry );
}


/***********************************************************************
 *           get_builtin_module
 */
static struct builtin_module *get_builtin_module( void *module )
{
    struct builtin_module *builtin;

    LIST_FOR_EACH_ENTRY( builtin, &builtin_modules, struct builtin_module, entry )
        if (builtin->module == module) return builtin;

    return NULL;
}


/***********************************************************************
 *           release_builtin_module
 */
static void release_builtin_module( void *module )
{
    struct builtin_module *builtin = get_builtin_module( module );

    if (!builtin) return;
    if (--builtin->refcount) return;
    list_remove( &builtin->entry );
    if (builtin->handle) dlclose( builtin->handle );
    if (builtin->unix_handle) dlclose( builtin->unix_handle );
    free( builtin->unix_path );
    free( builtin );
}


/***********************************************************************
 *           get_builtin_so_handle
 */
void *get_builtin_so_handle( void *module )
{
    sigset_t sigset;
    void *ret = NULL;
    struct builtin_module *builtin;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if ((builtin = get_builtin_module( module )))
    {
        ret = builtin->handle;
        if (ret) builtin->refcount++;
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return ret;
}


/***********************************************************************
 *           get_unixlib_funcs
 */
static NTSTATUS get_unixlib_funcs( void *so_handle, BOOL wow, const void **funcs, NTSTATUS (**entry)(void) )
{
    *funcs = dlsym( so_handle, wow ? "__wine_unix_call_wow64_funcs" : "__wine_unix_call_funcs" );
    if (!*funcs) *entry = dlsym( so_handle, "__wine_unix_lib_init" );
    return *funcs || *entry ? STATUS_SUCCESS : STATUS_ENTRYPOINT_NOT_FOUND;
}


/***********************************************************************
 *           load_builtin_unixlib
 */
static NTSTATUS load_builtin_unixlib( void *module, BOOL wow, const void **funcs )
{
    NTSTATUS (*entry)(void) = NULL;
    sigset_t sigset;
    NTSTATUS status = STATUS_DLL_NOT_FOUND;
    struct builtin_module *builtin;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if ((builtin = get_builtin_module( module )))
    {
        if (builtin->unix_path && !builtin->unix_handle)
        {
            builtin->unix_handle = dlopen( builtin->unix_path, RTLD_NOW );
            if (!builtin->unix_handle)
                WARN_(module)( "failed to load %s: %s\n", debugstr_a(builtin->unix_path), dlerror() );
        }
        if (builtin->unix_handle) status = get_unixlib_funcs( builtin->unix_handle, wow, funcs, &entry );
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    if (!status && entry) status = entry();
    return status;
}


/***********************************************************************
 *           set_builtin_unixlib_name
 */
NTSTATUS set_builtin_unixlib_name( void *module, const char *name )
{
    sigset_t sigset;
    NTSTATUS status = STATUS_SUCCESS;
    struct builtin_module *builtin;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if ((builtin = get_builtin_module( module )))
    {
        if (!builtin->unix_path) builtin->unix_path = strdup( name );
        else status = STATUS_IMAGE_ALREADY_LOADED;
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}


static inline int is_view_valloc( const struct file_view *view )
{
    return !(view->protect & (SEC_FILE | SEC_RESERVE | SEC_COMMIT));
}

/***********************************************************************
 *           get_page_vprot
 *
 * Return the page protection byte.
 */
static BYTE get_page_vprot( const void *addr )
{
    size_t idx = (size_t)addr >> page_shift;

#ifdef _WIN64
    if ((idx >> pages_vprot_shift) >= pages_vprot_size) return 0;
    if (!pages_vprot[idx >> pages_vprot_shift]) return 0;
    return pages_vprot[idx >> pages_vprot_shift][idx & pages_vprot_mask];
#else
    return pages_vprot[idx];
#endif
}


/***********************************************************************
 *           get_host_page_vprot
 *
 * Return the union of the page protection bytes of all the pages making up the host page.
 */
static BYTE get_host_page_vprot( const void *addr )
{
    size_t i, idx = (size_t)ROUND_ADDR( addr, host_page_mask ) >> page_shift;
    const BYTE *vprot_ptr;
    BYTE vprot = 0;

#ifdef _WIN64
    if ((idx >> pages_vprot_shift) >= pages_vprot_size) return 0;
    if (!pages_vprot[idx >> pages_vprot_shift]) return 0;
    assert( host_page_mask >> page_shift <= pages_vprot_mask );
    vprot_ptr = pages_vprot[idx >> pages_vprot_shift] + (idx & pages_vprot_mask);
#else
    vprot_ptr = pages_vprot + idx;
#endif
    for (i = 0; i < host_page_size / page_size; i++) vprot |= vprot_ptr[i];
    return vprot;
}


/***********************************************************************
 *           get_vprot_range_size
 *
 * Return the size of the region with equal masked vprot byte.
 * Also return the protections for the first page.
 * The function assumes that base and size are page aligned.
 */
static SIZE_T get_vprot_range_size( char *base, SIZE_T size, BYTE mask, BYTE *vprot )
{
    static const UINT_PTR word_from_byte = (UINT_PTR)0x101010101010101;
    static const UINT_PTR index_align_mask = sizeof(UINT_PTR) - 1;
    SIZE_T curr_idx, start_idx, end_idx, aligned_start_idx;
    UINT_PTR vprot_word, mask_word;
    const BYTE *vprot_ptr;

    TRACE("base %p, size %p, mask %#x.\n", base, (void *)size, mask);

    curr_idx = start_idx = (size_t)base >> page_shift;
    end_idx = start_idx + (size >> page_shift);

    aligned_start_idx = ROUND_SIZE( 0, start_idx, index_align_mask );
    if (aligned_start_idx > end_idx) aligned_start_idx = end_idx;

#ifdef _WIN64
    if (!(vprot_ptr = pages_vprot[curr_idx >> pages_vprot_shift]))
    {
        *vprot = 0;
        curr_idx = (curr_idx & ~pages_vprot_mask) + pages_vprot_mask + 1;
    }
    else
    {
        vprot_ptr += curr_idx & pages_vprot_mask;
        *vprot = *vprot_ptr;
    }
#else
    vprot_ptr = pages_vprot + curr_idx;
    *vprot = *vprot_ptr;
#endif

    /* Page count page table is at least the multiples of sizeof(UINT_PTR)
     * so we don't have to worry about crossing the boundary on unaligned idx values. */

    for (; curr_idx < aligned_start_idx; ++curr_idx, ++vprot_ptr)
        if ((*vprot ^ *vprot_ptr) & mask) return (curr_idx - start_idx) << page_shift;

    vprot_word = word_from_byte * *vprot;
    mask_word = word_from_byte * mask;
    while (curr_idx < end_idx)
    {
#ifdef _WIN64
        if (!(curr_idx & pages_vprot_mask) && !(vprot_ptr = pages_vprot[curr_idx >> pages_vprot_shift]))
        {
            if (*vprot & mask) return (curr_idx - start_idx) << page_shift;
            curr_idx += pages_vprot_mask + 1;
            continue;
        }
#endif
        if ((vprot_word ^ *(UINT_PTR *)vprot_ptr) & mask_word)
        {
            for (; curr_idx < end_idx; ++curr_idx, ++vprot_ptr)
                if ((*vprot ^ *vprot_ptr) & mask) break;
            return (curr_idx - start_idx) << page_shift;
        }
        curr_idx += sizeof(UINT_PTR);
        vprot_ptr += sizeof(UINT_PTR);
    }
    return size;
}

/* Bumped whenever a page protection byte changes in a way that can move the run
 * boundaries get_vprot_range_size() reports. VPROT_WRITEWATCH is exempt: it is masked
 * out of the run comparison and no MEMORY_BASIC_INFORMATION field derives from it.
 * Guarded by virtual_mutex along with the page table itself. */
static unsigned long long vprot_gen = 1;

/* Watch slice boundaries depend on view topology, enrollment and page
 * protections. Remember the address ranges changed since a plan was used.
 * Protected by virtual_mutex and enabled on the first plan query. */
static UINT64 watch_layout_gen;
static struct
{
    UINT_PTR start, end;
} watch_layout_changes[256];

/* A bounded address index lets narrow watch groups survive unrelated changes
 * after the journal wraps. Collisions and wide changes fall back to the journal. */
#define WATCH_LAYOUT_BUCKET_SHIFT 26u
#define WATCH_LAYOUT_BUCKET_COUNT 4096u
#define WATCH_LAYOUT_BUCKET_LIMIT 16u
static UINT64 watch_layout_bucket_start, watch_layout_bucket_global;
static UINT64 watch_layout_buckets[WATCH_LAYOUT_BUCKET_COUNT];

/* A pair stamp covers its region and the next one. An unaligned linear
 * readback can also touch the start of a third region. Keep 128 GiB of
 * consecutive addresses distinct so that the guest's different address
 * windows need not continually evict each other. Collisions outside this
 * span only invalidate extra proofs. */
#define READ_LAYOUT_REGION_SHIFT 21u
#define READ_LAYOUT_REGION_COUNT 65536u
static UINT64 read_layout_global, read_layout_regions[READ_LAYOUT_REGION_COUNT];
static UINT64 read_layout_pairs[READ_LAYOUT_REGION_COUNT], read_layout_triples[READ_LAYOUT_REGION_COUNT];
static BOOL read_layout_pairs_enabled, read_layout_triples_enabled;

/* Larger private watches have no single or paired region stamp. Remember
 * a bounded set of their exact ranges. Callers hold counter addresses, so
 * the counters stay put even after invalidation and slot reuse. All slot
 * updates are serialized by virtual_mutex. */
static struct
{
    UINT_PTR start, end;
    UINT64 sequence;
} private_watch_ranges[64];
static unsigned int private_watch_count, private_watch_next;
static UINT64 private_watch_sequence;

static void invalidate_private_watches( UINT_PTR start, UINT_PTR end )
{
    unsigned int i;

    for (i = 0; i < private_watch_count; ++i)
    {
        if (private_watch_ranges[i].start >= end || private_watch_ranges[i].end <= start) continue;
        private_watch_ranges[i].end = 0;
        __atomic_store_n( &private_watch_ranges[i].sequence, 0, __ATOMIC_RELEASE );
    }
    while (private_watch_count && !private_watch_ranges[private_watch_count - 1].end) --private_watch_count;
}

static void mirror_invalidate_range_locked( UINT_PTR start, UINT_PTR end );

static inline void watch_layout_changed( UINT_PTR start, UINT_PTR end )
{
    unsigned int slot;

    private_note_reset( start, end );
    mirror_invalidate_range_locked( start, end );
    if (!watch_layout_gen) return;
    if (private_watch_count) invalidate_private_watches( start, end );
    slot = ++watch_layout_gen % ARRAY_SIZE(watch_layout_changes);
    watch_layout_changes[slot].start = start;
    watch_layout_changes[slot].end = end;
    if (watch_layout_bucket_start && end > start)
    {
        UINT_PTR first = start >> WATCH_LAYOUT_BUCKET_SHIFT, last = (end - 1) >> WATCH_LAYOUT_BUCKET_SHIFT;

        if (last - first >= WATCH_LAYOUT_BUCKET_LIMIT) watch_layout_bucket_global = watch_layout_gen;
        else
            while (first <= last)
            {
                watch_layout_buckets[first % WATCH_LAYOUT_BUCKET_COUNT] = watch_layout_gen;
                ++first;
            }
    }
    if (read_layout_global && end > start)
    {
        UINT_PTR first = start >> READ_LAYOUT_REGION_SHIFT, last = (end - 1) >> READ_LAYOUT_REGION_SHIFT;

        /* Reservations spanning tens of MiB are common while streaming.
         * Only use the global stamp when the change covers every slot. */
        if (last - first >= READ_LAYOUT_REGION_COUNT - 1)
            __atomic_store_n( &read_layout_global, watch_layout_gen, __ATOMIC_RELEASE );
        else
        {
            UINT_PTR region;

            for (region = first; region <= last; ++region)
                __atomic_store_n( &read_layout_regions[region % READ_LAYOUT_REGION_COUNT], watch_layout_gen,
                        __ATOMIC_RELEASE );
            if (read_layout_pairs_enabled)
                for (region = first ? first - 1 : first; region <= last; ++region)
                    __atomic_store_n( &read_layout_pairs[region % READ_LAYOUT_REGION_COUNT], watch_layout_gen,
                            __ATOMIC_RELEASE );
            if (read_layout_triples_enabled)
                for (region = first > 1 ? first - 2 : 0; region <= last; ++region)
                    __atomic_store_n( &read_layout_triples[region % READ_LAYOUT_REGION_COUNT], watch_layout_gen,
                            __ATOMIC_RELEASE );
        }
    }
}

static void set_view_physical_mapping( struct file_view *view )
{
    /* A physical mapping anywhere in the view ends its private-watch
     * classification, including for ranges outside the remapped pages. */
    if (!view->has_phys_frames && view->gameos_write_watch)
        watch_layout_changed( (UINT_PTR)view->base, (UINT_PTR)view->base + view->size );
    view->has_phys_frames = TRUE;
}

/***********************************************************************
 *           set_page_vprot
 *
 * Set a range of page protection bytes.
 */
static void set_page_vprot( const void *addr, size_t size, BYTE vprot )
{
    size_t idx = (size_t)addr >> page_shift;
    size_t end = ((size_t)addr + size + page_mask) >> page_shift;

    vprot_gen++;
    watch_layout_changed( idx << page_shift, end << page_shift );
#ifdef _WIN64
    while (idx >> pages_vprot_shift != end >> pages_vprot_shift)
    {
        size_t dir_size = pages_vprot_mask + 1 - (idx & pages_vprot_mask);
        memset( pages_vprot[idx >> pages_vprot_shift] + (idx & pages_vprot_mask), vprot, dir_size );
        idx += dir_size;
    }
    memset( pages_vprot[idx >> pages_vprot_shift] + (idx & pages_vprot_mask), vprot, end - idx );
#else
    memset( pages_vprot + idx, vprot, end - idx );
#endif
}


/***********************************************************************
 *           reset_page_vprot
 *
 * Reset a range of page protection bytes to zero.
 */
static void reset_page_vprot( const void *addr, size_t size )
{
    size_t idx = (size_t)addr >> page_shift;
    size_t end = ((size_t)addr + size + page_mask) >> page_shift;

    vprot_gen++;
    watch_layout_changed( idx << page_shift, end << page_shift );
#ifdef _WIN64
    while (idx >> pages_vprot_shift != end >> pages_vprot_shift)
    {
        size_t dir_size = pages_vprot_mask + 1 - (idx & pages_vprot_mask);
        if (pages_vprot[idx >> pages_vprot_shift])
            memset( pages_vprot[idx >> pages_vprot_shift] + (idx & pages_vprot_mask), 0, dir_size );
        idx += dir_size;
    }
    if (pages_vprot[idx >> pages_vprot_shift])
        memset( pages_vprot[idx >> pages_vprot_shift] + (idx & pages_vprot_mask), 0, end - idx );
#else
    memset( pages_vprot + idx, 0, end - idx );
#endif
}


/***********************************************************************
 *           set_page_vprot_bits
 *
 * Set or clear bits in a range of page protection bytes.
 */
static void set_page_vprot_bits( const void *addr, size_t size, BYTE set, BYTE clear )
{
    size_t idx = (size_t)addr >> page_shift;
    size_t end = ((size_t)addr + size + page_mask) >> page_shift;

    /* Software write watch toggles VPROT_WRITEWATCH constantly. Leaving the generation
     * alone for it keeps those updates from flushing the query cache. */
    if ((set | clear) & ~VPROT_WRITEWATCH)
    {
        vprot_gen++;
        watch_layout_changed( idx << page_shift, end << page_shift );
    }

#ifdef _WIN64
    for ( ; idx < end; idx++)
    {
        BYTE *ptr = pages_vprot[idx >> pages_vprot_shift];
        if (!ptr || !ptr[idx & pages_vprot_mask]) continue;
        ptr[idx & pages_vprot_mask] = (ptr[idx & pages_vprot_mask] & ~clear) | set;
    }
#else
    for ( ; idx < end; idx++) if (pages_vprot[idx]) pages_vprot[idx] = (pages_vprot[idx] & ~clear) | set;
#endif
}


/***********************************************************************
 *           set_page_vprot_default
 *
 * Set a default value for page protection bytes that are not set yet.
 */
static void set_page_vprot_default( const void *addr, size_t size, BYTE vprot )
{
    size_t idx = (size_t)addr >> page_shift;
    size_t end = ((size_t)addr + size + page_mask) >> page_shift;

#ifdef _WIN64
    for ( ; idx < end; idx++)
    {
        BYTE *ptr = pages_vprot[idx >> pages_vprot_shift] + (idx & pages_vprot_mask);
        if (!*ptr) *ptr = vprot;
    }
#else
    for ( ; idx < end; idx++) if (!pages_vprot[idx]) pages_vprot[idx] = vprot;
#endif
}


/***********************************************************************
 *           set_page_vprot_exec_write_protect
 *
 * Write protect pages that are executable.
 */
static BOOL set_page_vprot_exec_write_protect( const void *addr, size_t size )
{
    BOOL ret = FALSE;
#ifdef _WIN64 /* only supported on 64-bit so assume 2-level table */
    size_t idx = (size_t)addr >> page_shift;
    size_t end = ((size_t)addr + size + page_mask) >> page_shift;

    for ( ; idx < end; idx++)
    {
        BYTE *ptr = pages_vprot[idx >> pages_vprot_shift];
        if (!ptr || !is_vprot_exec_write( ptr[idx & pages_vprot_mask] )) continue;
        ptr[idx & pages_vprot_mask] |= VPROT_WRITEWATCH;
        ret = TRUE;
    }
#endif
    return ret;
}


/***********************************************************************
 *           alloc_pages_vprot
 *
 * Allocate the page protection bytes for a given range.
 */
static BOOL alloc_pages_vprot( const void *addr, size_t size )
{
#ifdef _WIN64
    size_t idx = (size_t)addr >> page_shift;
    size_t end = ((size_t)addr + size + page_mask) >> page_shift;
    size_t i;
    void *ptr;

    assert( end <= pages_vprot_size << pages_vprot_shift );
    for (i = idx >> pages_vprot_shift; i < (end + pages_vprot_mask) >> pages_vprot_shift; i++)
    {
        if (pages_vprot[i]) continue;
        if ((ptr = anon_mmap_alloc( pages_vprot_mask + 1, PROT_READ | PROT_WRITE )) == MAP_FAILED)
        {
            ERR( "anon mmap error %s for vprot table, size %08lx\n", strerror(errno), pages_vprot_mask + 1 );
            return FALSE;
        }
        pages_vprot[i] = ptr;
    }
#endif
    return TRUE;
}


static inline UINT64 maskbits( size_t idx )
{
    return ~(UINT64)0 << (idx & 63);
}

/***********************************************************************
 *           set_arm64ec_range
 */
static void set_arm64ec_range( const void *addr, size_t size )
{
    UINT64 *map = arm64ec_view->base;
    size_t idx = (size_t)addr >> page_shift;
    size_t end = ((size_t)addr + size + page_mask) >> page_shift;
    size_t pos = idx / 64;
    size_t end_pos = end / 64;

    if (end_pos > pos)
    {
        map[pos++] |= maskbits( idx );
        while (pos < end_pos) map[pos++] = ~(UINT64)0;
        if (end & 63) map[pos] |= ~maskbits( end );
    }
    else map[pos] |= maskbits( idx ) & ~maskbits( end );
}


/***********************************************************************
 *           clear_arm64ec_range
 */
static void clear_arm64ec_range( const void *addr, size_t size )
{
    UINT64 *map = arm64ec_view->base;
    size_t idx = (size_t)addr >> page_shift;
    size_t end = ((size_t)addr + size + page_mask) >> page_shift;
    size_t pos = idx / 64;
    size_t end_pos = end / 64;

    if (end_pos > pos)
    {
        map[pos++] &= ~maskbits( idx );
        while (pos < end_pos) map[pos++] = 0;
        if (end & 63) map[pos] &= maskbits( end );
    }
    else map[pos] &= ~maskbits( idx ) | maskbits( end );
}


/***********************************************************************
 *           compare_view
 *
 * View comparison function used for the rb tree.
 */
static int compare_view( const void *addr, const struct wine_rb_entry *entry )
{
    struct file_view *view = WINE_RB_ENTRY_VALUE( entry, struct file_view, entry );

    if (addr < view->base) return -1;
    if (addr > view->base) return 1;
    return 0;
}


/***********************************************************************
 *           get_prot_str
 */
static const char *get_prot_str( BYTE prot )
{
    static char buffer[6];
    buffer[0] = (prot & VPROT_COMMITTED) ? 'c' : '-';
    buffer[1] = (prot & VPROT_GUARD) ? 'g' : ((prot & VPROT_WRITEWATCH) ? 'H' : '-');
    buffer[2] = (prot & VPROT_READ) ? 'r' : '-';
    buffer[3] = (prot & VPROT_WRITECOPY) ? 'W' : ((prot & VPROT_WRITE) ? 'w' : '-');
    buffer[4] = (prot & VPROT_EXEC) ? 'x' : '-';
    buffer[5] = 0;
    return buffer;
}


/***********************************************************************
 *           get_unix_prot
 *
 * Convert page protections to protection for mmap/mprotect.
 */
static int get_unix_prot( BYTE vprot )
{
    int prot = 0;
    if ((vprot & VPROT_COMMITTED) && !(vprot & VPROT_GUARD))
    {
        if (vprot & VPROT_READ) prot |= PROT_READ;
        if (vprot & VPROT_WRITE) prot |= PROT_WRITE | PROT_READ;
        if (vprot & VPROT_WRITECOPY) prot |= PROT_WRITE | PROT_READ;
        if (vprot & VPROT_EXEC) prot |= PROT_EXEC | PROT_READ;
        if (vprot & VPROT_WRITEWATCH) prot &= ~PROT_WRITE;
    }
    if (!prot) prot = PROT_NONE;
    return prot;
}


/***********************************************************************
 *           dump_view
 */
static void dump_view( struct file_view *view )
{
    UINT i, count;
    char *addr = view->base;
    BYTE prot = get_page_vprot( addr );

    TRACE( "View: %p - %p %s", addr, addr + view->size - 1, get_prot_str(view->protect) );
    if (view->protect & VPROT_SYSTEM)
        TRACE( " (builtin image)\n" );
    else if (view->protect & VPROT_FREE_PLACEHOLDER)
        TRACE( " (placeholder)\n" );
    else if (view->protect & SEC_IMAGE)
        TRACE( " (image)\n" );
    else if (view->protect & SEC_FILE)
        TRACE( " (file)\n" );
    else if (view->protect & (SEC_RESERVE | SEC_COMMIT))
        TRACE( " (anonymous)\n" );
    else
        TRACE( " (valloc)\n");

    for (count = i = 1; i < view->size >> page_shift; i++, count++)
    {
        BYTE next = get_page_vprot( addr + (count << page_shift) );
        if (next == prot) continue;
        TRACE( "      %p - %p %s\n",
                 addr, addr + (count << page_shift) - 1, get_prot_str(prot) );
        addr += (count << page_shift);
        prot = next;
        count = 0;
    }
    if (count)
        TRACE( "      %p - %p %s\n",
                 addr, addr + (count << page_shift) - 1, get_prot_str(prot) );

    if (TRACE_ON(mem_areas)) dump_mem_areas();
}


/***********************************************************************
 *           VIRTUAL_Dump
 */
#ifdef WINE_VM_DEBUG
static void VIRTUAL_Dump(void)
{
    sigset_t sigset;
    struct file_view *view;

    TRACE( "Dump of all virtual memory views:\n" );
    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    WINE_RB_FOR_EACH_ENTRY( view, &views_tree, struct file_view, entry )
    {
        dump_view( view );
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
}
#endif


/***********************************************************************
 *           find_view
 *
 * Find the view containing a given address. virtual_mutex must be held by caller.
 *
 * PARAMS
 *      addr  [I] Address
 *
 * RETURNS
 *	View: Success
 *	NULL: Failure
 */
static struct file_view *find_view( const void *addr, size_t size )
{
    struct wine_rb_entry *ptr = views_tree.root;

    if ((const char *)addr + size < (const char *)addr) return NULL; /* overflow */

    while (ptr)
    {
        struct file_view *view = WINE_RB_ENTRY_VALUE( ptr, struct file_view, entry );

        if (view->base > addr) ptr = ptr->left;
        else if ((const char *)view->base + view->size <= (const char *)addr) ptr = ptr->right;
        else if ((const char *)view->base + view->size < (const char *)addr + size) break;  /* size too large */
        else return view;
    }
    return NULL;
}


/***********************************************************************
 *           is_write_watch_range
 */
static inline BOOL is_write_watch_range( const void *addr, size_t size )
{
    struct file_view *view = find_view( addr, size );
    if (view) return !!(view->protect & VPROT_WRITEWATCH);
    if (use_kernel_writewatch && size)
    {
        const char *cur = addr, *end = cur + size;
        while (cur < end)
        {
            view = find_view( cur, page_size );
            if (!view || !(view->protect & VPROT_WRITEWATCH)) return FALSE;
            cur = (const char *)view->base + view->size;
        }
        return TRUE;
    }
    return FALSE;
}


/***********************************************************************
 *           find_view_range
 *
 * Find the first view overlapping at least part of the specified range.
 * virtual_mutex must be held by caller.
 */
static struct file_view *find_view_range( const void *addr, size_t size )
{
    struct wine_rb_entry *ptr = views_tree.root;

    while (ptr)
    {
        struct file_view *view = WINE_RB_ENTRY_VALUE( ptr, struct file_view, entry );

        if ((const char *)view->base >= (const char *)addr + size) ptr = ptr->left;
        else if ((const char *)view->base + view->size <= (const char *)addr) ptr = ptr->right;
        else return view;
    }
    return NULL;
}


/***********************************************************************
 *           find_view_inside_range
 *
 * Find first (resp. last, if top_down) view inside a range.
 * virtual_mutex must be held by caller.
 */
static struct wine_rb_entry *find_view_inside_range( void **base_ptr, void **end_ptr, int top_down )
{
    struct wine_rb_entry *first = NULL, *ptr = views_tree.root;
    void *base = *base_ptr, *end = *end_ptr;

    /* find the first (resp. last) view inside the range */
    while (ptr)
    {
        struct file_view *view = WINE_RB_ENTRY_VALUE( ptr, struct file_view, entry );
        if ((char *)view->base + view->size >= (char *)end)
        {
            end = min( end, view->base );
            ptr = ptr->left;
        }
        else if (view->base <= base)
        {
            base = max( (char *)base, (char *)view->base + view->size );
            ptr = ptr->right;
        }
        else
        {
            first = ptr;
            ptr = top_down ? ptr->right : ptr->left;
        }
    }

    *base_ptr = base;
    *end_ptr = end;
    return first;
}


/***********************************************************************
 *           try_map_free_area
 *
 * Try mmaping some expected free memory region, eventually stepping and
 * retrying inside it, and return where it actually succeeded, or NULL.
 */
static void* try_map_free_area( void *base, void *end, ptrdiff_t step,
                                void *start, size_t size, int unix_prot )
{
    while (start && base <= start && (char*)start + size <= (char*)end)
    {
        if (anon_mmap_tryfixed( start, size, unix_prot, 0 ) != MAP_FAILED) return start;
        TRACE( "Found free area is already mapped, start %p.\n", start );
        if (errno != EEXIST)
        {
            ERR( "mmap() error %s, range %p-%p, unix_prot %#x.\n",
                 strerror(errno), start, (char *)start + size, unix_prot );
            return NULL;
        }
        if ((step > 0 && (char *)end - (char *)start < step) ||
            (step < 0 && (char *)start - (char *)base < -step) ||
            step == 0)
            break;
        start = (char *)start + step;
    }

    return NULL;
}


/***********************************************************************
 *           map_free_area
 *
 * Find a free area between views inside the specified range and map it.
 * virtual_mutex must be held by caller.
 */
static void *map_free_area( void *base, void *end, size_t size, int top_down, int unix_prot, size_t align_mask )
{
    struct wine_rb_entry *first = find_view_inside_range( &base, &end, top_down );
    ptrdiff_t step = top_down ? -(align_mask + 1) : (align_mask + 1);
    void *start;

    if (top_down)
    {
        start = ROUND_ADDR( (char *)end - size, align_mask );
        if (start >= end || start < base) return NULL;

        while (first)
        {
            struct file_view *view = WINE_RB_ENTRY_VALUE( first, struct file_view, entry );
            if ((start = try_map_free_area( max( (char *)base, (char *)view->base + view->size ),
                                            (char *)start + size, step, start, size, unix_prot )))
                return start;
            start = ROUND_ADDR( (char *)view->base - size, align_mask );
            /* stop if remaining space is not large enough */
            if (!start || start >= end || start < base) return NULL;
            first = rb_prev( first );
        }
    }
    else
    {
        start = ROUND_ADDR( (char *)base + align_mask, align_mask );
        if (!start || start >= end || (char *)end - (char *)start < size) return NULL;

        while (first)
        {
            struct file_view *view = WINE_RB_ENTRY_VALUE( first, struct file_view, entry );
            if ((start = try_map_free_area( start, min( end, view->base ), step, start, size, unix_prot )))
                return start;
            start = ROUND_ADDR( (char *)view->base + view->size + align_mask, align_mask );
            /* stop if remaining space is not large enough */
            if (!start || start >= end || (char *)end - (char *)start < size) return NULL;
            first = rb_next( first );
        }
    }
    return try_map_free_area( base, end, step, start, size, unix_prot );
}


/***********************************************************************
 *           alloc_free_area
 *
 * Alloc memory from a free area inside the specified range.
 * virtual_mutex must be held by caller.
 */
static void *alloc_free_area( void *limit_low, void *limit_high, size_t size, int top_down,
                              int unix_prot, size_t align_mask )
{
    void *start, *end, *ptr = NULL;
    unsigned int area;

    limit_low = (void *)ROUND_SIZE( 0, limit_low, align_mask );
    limit_high = ROUND_ADDR( limit_high, host_page_mask );

    if (top_down)
    {
        end = limit_high;
        for (area = find_mem_area( end ); end > limit_low; end = mem_area_end( --area ))
        {
            if (mem_area_state( area ) != AREA_FREE) continue;
            start = ROUND_ADDR( (char *)mem_area_base( area ) + align_mask, align_mask );
            if (start >= end || (char *)end - (char *)start < size) continue;
            if ((ptr = map_free_area( start, end, size, top_down, unix_prot, align_mask ))) return ptr;
        }
    }
    else
    {
        start = limit_low;
        for (area = find_mem_area( start ); start < limit_high; start = mem_area_base( ++area ))
        {
            if (mem_area_state( area ) != AREA_FREE) continue;
            start = ROUND_ADDR( (char *)start + align_mask, align_mask );
            end = min( limit_high, mem_area_end( area ));
            if (start >= end || (char *)end - (char *)start < size) continue;
            if ((ptr = map_free_area( start, end, size, top_down, unix_prot, align_mask ))) return ptr;
        }
    }
    return NULL;
}

#ifndef _WIN64

/***********************************************************************
 *           free_reserved_memory
 *
 * Free reserved areas within a given range.
 */
static void free_reserved_memory( void *start, void *end )
{
    unsigned int area;

    assert( !((UINT_PTR)start & granularity_mask) );
    assert( !((UINT_PTR)end & granularity_mask) );

    for (area = find_mem_area( start ); start < end; start = mem_area_base( ++area ))
    {
        if (mem_area_state( area ) == AREA_RESERVED)
        {
            size_t size = (char *)min( end, mem_area_end( area )) - (char *)start;
            munmap( start, size );
            set_mem_area_state( start, size, AREA_FREE );
            area = find_mem_area( start );  /* area offsets have changed */
        }
    }
}


/***********************************************************************
 *           virtual_release_address_space
 *
 * Release some address space once we have loaded and initialized the app.
 */
static void virtual_release_address_space(void)
{
    low_range.end = (void *)0x20000000;
    free_reserved_memory( low_range.end, high_range.start );
}

#endif  /* _WIN64 */


/***********************************************************************
 *           unmap_area
 *
 * Unmap an area, or simply replace it by an empty mapping if it is
 * in a reserved area. virtual_mutex must be held by caller.
 */
static void unmap_area( void *start, size_t size )
{
    unsigned int area;
    void *end;

    assert( !((UINT_PTR)start & host_page_mask) );
    size = ROUND_SIZE( 0, size, host_page_mask );
    end = (char *)start + size;

    for (area = find_mem_area( start ); start < end; start = mem_area_base( ++area ))
    {
        size_t size = (char *)min( end, mem_area_end( area )) - (char *)start;

        if (mem_area_state( area ) == AREA_FREE) munmap( start, size );
        else anon_mmap_fixed( start, size, PROT_NONE, MAP_NORESERVE );
    }
}


/***********************************************************************
 *           alloc_view
 *
 * Allocate a new view. virtual_mutex must be held by caller.
 */
static struct file_view *alloc_view(void)
{
    struct file_view *ret;

    if (next_free_view)
    {
        ret = next_free_view;
        next_free_view = *(struct file_view **)ret;
    }
    else
    {
        if (view_block_start == view_block_end)
        {
            void *ptr = anon_mmap_alloc( view_block_size, PROT_READ | PROT_WRITE );
            if (ptr == MAP_FAILED) return NULL;
            view_block_start = ptr;
            view_block_end = view_block_start + view_block_size / sizeof(*view_block_start);
        }
        ret = view_block_start++;
    }
    /* free_view() only overwrites the first pointer of the struct, so a recycled view
     * still carries the previous occupant's cached run. Clear it here rather than in
     * create_view(), which remove_pages_from_view() bypasses. */
    ret->query_run_start = ret->query_run_end = NULL;
    ret->has_phys_frames = FALSE;
    ret->gameos_write_watch = FALSE;
    return ret;
}


/***********************************************************************
 *           free_view
 *
 * Free memory for view structure. virtual_mutex must be held by caller.
 */
static void free_view( struct file_view *view )
{
    *(struct file_view **)view = next_free_view;
    next_free_view = view;
}


/* Remember only that an interval fits in a single write-watch view. The
 * kernel still checks the PTEs and resets the requested pages on every pass.
 * Cache by the 64K cell containing the first byte. Collisions and large or
 * mixed views fall back to find_view() under virtual_mutex.
 *
 * The base page and page count fit in one atomic word for ordinary 64-bit
 * views. Never publish a pointer to a file_view, which can be recycled as
 * soon as virtual_mutex is released. Fills and invalidations hold that lock. */
#define WATCH_VIEW_SIZE_BITS 24
#define WATCH_VIEW_SIZE_MASK ((1ull << WATCH_VIEW_SIZE_BITS) - 1)
static UINT64 watch_views[16384][4];
static BOOL watch_views_used, watch_views_disabled;

static inline UINT64 *watch_view_bucket( UINT64 cell )
{
    return watch_views[((cell * 2654435761u) >> 18) % ARRAY_SIZE(watch_views)];
}

static UINT_PTR lookup_watch_view( const struct gameos_watch_interval *iv )
{
    UINT64 *bucket = watch_view_bucket( iv->start >> 16 );
    unsigned int i;

    if (iv->end <= iv->start || ((iv->start | iv->end) & page_mask)) return 0;
    for (i = 0; i < ARRAY_SIZE(watch_views[0]); ++i)
    {
        UINT64 entry = __atomic_load_n( &bucket[i], __ATOMIC_ACQUIRE );
        UINT64 base = (entry >> WATCH_VIEW_SIZE_BITS) << page_shift;

        if (base && iv->start >= base && iv->end - base <= (entry & WATCH_VIEW_SIZE_MASK) << page_shift)
            return base;
    }
    return 0;
}

static void remember_watch_view( const struct file_view *view, UINT64 start )
{
    UINT64 *bucket = watch_view_bucket( start >> 16 ), base = (UINT_PTR)view->base >> page_shift;
    UINT64 size = view->size >> page_shift, entry;
    unsigned int i;

    if (!base || base > (~(UINT64)0 >> WATCH_VIEW_SIZE_BITS) || size > WATCH_VIEW_SIZE_MASK) return;
    entry = (base << WATCH_VIEW_SIZE_BITS) | size;
    for (i = 0; i < ARRAY_SIZE(watch_views[0]); ++i)
    {
        if (bucket[i] == entry) return;
        if (!bucket[i]) break;
    }
    if (i == ARRAY_SIZE(watch_views[0])) i = (base >> 4) % ARRAY_SIZE(watch_views[0]);
    watch_views_used = TRUE;
    __atomic_store_n( &bucket[i], entry, __ATOMIC_RELEASE );
}

/* Forget the old extent on removal, split, or conversion to a placeholder.
 * Bound eviction work by the size of the table even for a large reservation. */
static void forget_watch_view( const struct file_view *view )
{
    UINT64 base, first, count, i;
    unsigned int j;

    if (!watch_views_used || !(view->protect & VPROT_WRITEWATCH)) return;
    base = (UINT_PTR)view->base >> page_shift;
    first = (UINT_PTR)view->base >> 16;
    count = (((UINT_PTR)view->base + view->size - 1) >> 16) - first + 1;
    for (i = 0; i < min( count, ARRAY_SIZE(watch_views) ); ++i)
    {
        UINT64 *bucket = count >= ARRAY_SIZE(watch_views) ? watch_views[i] : watch_view_bucket( first + i );

        for (j = 0; j < ARRAY_SIZE(watch_views[0]); ++j)
            if ((bucket[j] >> WATCH_VIEW_SIZE_BITS) == base)
                __atomic_store_n( &bucket[j], 0, __ATOMIC_RELEASE );
    }
}

/***********************************************************************
 *           unregister_view
 *
 * Remove view from the tree and update mem areas. virtual_mutex must be held by caller.
 */
static void unregister_view( struct file_view *view )
{
    forget_watch_view( view );
    watch_layout_changed( (UINT_PTR)view->base, (UINT_PTR)view->base + view->size );
    mem_area_remove_view( view );
    wine_rb_remove( &views_tree, &view->entry );
}


/***********************************************************************
 *           delete_view
 *
 * Deletes a view. virtual_mutex must be held by caller.
 */
static void phys_va_forget_range_locked( const void *base, SIZE_T size );
static void phys_note_write_range_locked( const void *base, SIZE_T size );
static void phys_note_watch_results_locked( const void *base, SIZE_T size,
        void *const *addresses, ULONG_PTR count, BOOL failed );

static void delete_view( struct file_view *view ) /* [in] View */
{
    if (view->has_phys_frames) phys_va_forget_range_locked( view->base, view->size );
    if (!(view->protect & VPROT_SYSTEM)) unmap_area( view->base, view->size );
    reset_page_vprot( view->base, view->size );
    if (view->protect & VPROT_ARM64EC) clear_arm64ec_range( view->base, view->size );
    unregister_view( view );
    free_view( view );
}


/***********************************************************************
 *           register_view
 *
 * Add view to the tree and update mem areas. virtual_mutex must be held by caller.
 */
static void register_view( struct file_view *view )
{
    watch_layout_changed( (UINT_PTR)view->base, (UINT_PTR)view->base + view->size );
    wine_rb_put( &views_tree, view->base, &view->entry );
    mem_area_add_view( view );
}


/***********************************************************************
 *           create_view
 *
 * Create a view. virtual_mutex must be held by caller.
 */
static NTSTATUS create_view( struct file_view **view_ret, void *base, size_t size, unsigned int vprot )
{
    struct file_view *view;

    assert( !((UINT_PTR)base & host_page_mask) );
    assert( !(size & page_mask) );

    /* Check for overlapping views. This can happen if the previous view
     * was a system view that got unmapped behind our back. In that case
     * we recover by simply deleting it. */

    while ((view = find_view_range( base, size )))
    {
        TRACE( "overlapping view %p-%p for %p-%p\n",
               view->base, (char *)view->base + view->size, base, (char *)base + size );
        assert( view->protect & VPROT_SYSTEM );
        delete_view( view );
    }

    if (!(view = alloc_view()))
    {
        FIXME( "out of memory for %p-%p\n", base, (char *)base + size );
        return STATUS_NO_MEMORY;
    }

    view->base    = base;
    view->size    = size;
    view->protect = vprot;
    if (use_kernel_writewatch) vprot &= ~VPROT_WRITEWATCH;

    if (vprot & VPROT_COMMITTED)
    {
        if (!alloc_pages_vprot( base, size ))
        {
            free_view( view );
            return STATUS_NO_MEMORY;
        }
        set_page_vprot( base, size, vprot );
    }

    register_view( view );
    kernel_writewatch_register_range( view, view->base, view->size, TRUE );

    *view_ret = view;
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           get_win32_prot
 *
 * Convert page protections to Win32 flags.
 */
static DWORD get_win32_prot( BYTE vprot, unsigned int map_prot )
{
    DWORD ret = VIRTUAL_Win32Flags[vprot & 0x0f];
    if (vprot & VPROT_GUARD) ret |= PAGE_GUARD;
    if (map_prot & SEC_NOCACHE) ret |= PAGE_NOCACHE;
    return ret;
}


/***********************************************************************
 *           get_vprot_flags
 *
 * Build page protections from Win32 flags.
 */
static NTSTATUS get_vprot_flags( DWORD protect, unsigned int *vprot, BOOL image )
{
    switch(protect & 0xff)
    {
    case PAGE_READONLY:
        *vprot = VPROT_READ;
        break;
    case PAGE_READWRITE:
        if (image)
            *vprot = VPROT_READ | VPROT_WRITECOPY;
        else
            *vprot = VPROT_READ | VPROT_WRITE;
        break;
    case PAGE_WRITECOPY:
        *vprot = VPROT_READ | VPROT_WRITECOPY;
        break;
    case PAGE_EXECUTE:
        *vprot = VPROT_EXEC;
        break;
    case PAGE_EXECUTE_READ:
        *vprot = VPROT_EXEC | VPROT_READ;
        break;
    case PAGE_EXECUTE_READWRITE:
        if (image)
            *vprot = VPROT_EXEC | VPROT_READ | VPROT_WRITECOPY;
        else
            *vprot = VPROT_EXEC | VPROT_READ | VPROT_WRITE;
        break;
    case PAGE_EXECUTE_WRITECOPY:
        *vprot = VPROT_EXEC | VPROT_READ | VPROT_WRITECOPY;
        break;
    case PAGE_NOACCESS:
        *vprot = 0;
        break;
    default:
        return STATUS_INVALID_PAGE_PROTECTION;
    }
    if (protect & PAGE_GUARD) *vprot |= VPROT_GUARD;
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           mprotect_exec
 *
 * Wrapper for mprotect, adds PROT_EXEC if forced by force_exec_prot
 */
static inline int mprotect_exec( void *base, size_t size, int unix_prot )
{
    if (write_exec_disallowed && (unix_prot & PROT_WRITE))
        return mprotect( base, size, unix_prot & ~PROT_EXEC );

    if (needs_force_exec( base ) && (unix_prot & PROT_READ) && !(unix_prot & PROT_EXEC))
    {
        TRACE( "forcing exec permission on %p-%p\n", base, (char *)base + size - 1 );
        if (!mprotect( base, size, unix_prot | PROT_EXEC )) return 0;
        /* exec + write may legitimately fail, in that case fall back to write only */
        if (!(unix_prot & PROT_WRITE)) return -1;
    }

    return mprotect( base, size, unix_prot );
}


/***********************************************************************
 *           mprotect_range
 *
 * Call mprotect on a page range, applying the protections from the per-page byte.
 */
static int mprotect_range( void *base, size_t size, BYTE set, BYTE clear )
{
    size_t i, count;
    char *addr = ROUND_ADDR( base, host_page_mask );
    int prot, next;
    BYTE vprot;

    size = ROUND_SIZE( base, size, host_page_mask );

    vprot = get_host_page_vprot( addr );
    prot = get_unix_prot( (vprot & ~clear) | set );
    for (count = i = 1; i < size / host_page_size; i++, count++)
    {
        vprot = get_host_page_vprot( addr + count * host_page_size );
        next = get_unix_prot( (vprot & ~clear) | set );
        if (next == prot) continue;
        if (mprotect_exec( addr, count * host_page_size, prot )) return -1;
        addr += count * host_page_size;
        prot = next;
        count = 0;
    }
    return mprotect_exec( addr, count * host_page_size, prot );
}


/***********************************************************************
 *           set_vprot
 *
 * Change the protection of a range of pages.
 */
static BOOL set_vprot( struct file_view *view, void *base, size_t size, BYTE vprot )
{
    if (!use_kernel_writewatch && view->protect & VPROT_WRITEWATCH)
    {
        set_page_vprot_default( base, size, vprot | VPROT_WRITEWATCH );
        /* each page may need different protections depending on write watch flag */
        set_page_vprot_bits( base, size, vprot & ~VPROT_WRITEWATCH, ~vprot & ~VPROT_WRITEWATCH );
    }
    else
    {
        if (enable_write_exceptions && is_vprot_exec_write( vprot )) vprot |= VPROT_WRITEWATCH;
        else if (use_kernel_writewatch && view->protect & VPROT_WRITEWATCH) vprot &= ~VPROT_WRITEWATCH;
        set_page_vprot( base, size, vprot );
    }
    return !mprotect_range( base, size, 0, 0 );
}


/***********************************************************************
 *           set_protection
 *
 * Set page protections on a range of pages
 */
static NTSTATUS set_protection( struct file_view *view, void *base, SIZE_T size, ULONG protect )
{
    unsigned int vprot;
    NTSTATUS status;

    if ((status = get_vprot_flags( protect, &vprot, view->protect & SEC_IMAGE ))) return status;
    if (is_view_valloc( view ))
    {
        if (vprot & VPROT_WRITECOPY) return STATUS_INVALID_PAGE_PROTECTION;
    }
    else
    {
        BYTE access = vprot & (VPROT_READ | VPROT_WRITE | VPROT_EXEC);
        if ((view->protect & access) != access) return STATUS_INVALID_PAGE_PROTECTION;
    }

    if (!alloc_pages_vprot( base, size )) return STATUS_NO_MEMORY;
    if (!set_vprot( view, base, size, vprot | VPROT_COMMITTED )) return STATUS_ACCESS_DENIED;
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           commit_arm64ec_map
 *
 * Make sure that the pages corresponding to the address range of the view
 * are committed in the ARM64EC code map.
 */
static void commit_arm64ec_map( struct file_view *view )
{
    size_t start = ((size_t)view->base >> page_shift) / 8;
    size_t end = (((size_t)view->base + view->size) >> page_shift) / 8;
    size_t size = ROUND_SIZE( start, end + 1 - start, page_mask );
    void *base = ROUND_ADDR( (char *)arm64ec_view->base + start, page_mask );

    view->protect |= VPROT_ARM64EC;
    set_vprot( arm64ec_view, base, size, VPROT_READ | VPROT_WRITE | VPROT_COMMITTED );
}


/***********************************************************************
 *           update_write_watches
 */
static void update_write_watches( void *base, size_t size, size_t accessed_size )
{
    TRACE( "updating watch %p-%p-%p\n", base, (char *)base + accessed_size, (char *)base + size );
    /* clear write watch flag on accessed pages */
    set_page_vprot_bits( base, accessed_size, 0, VPROT_WRITEWATCH );
    /* restore page protections on the entire range */
    mprotect_range( base, size, 0, 0 );
}


/***********************************************************************
 *           reset_write_watches
 *
 * Reset write watches in a memory range.
 */
static void reset_write_watches( void *base, SIZE_T size )
{
    if (use_kernel_writewatch)
    {
        phys_note_write_range_locked( base, size );
        kernel_writewatch_reset( base, size );
        if (!enable_write_exceptions) return;
        if (!set_page_vprot_exec_write_protect( base, size )) return;
    }
    else set_page_vprot_bits( base, size, VPROT_WRITEWATCH, 0 );

    mprotect_range( base, size, 0, 0 );
}


/***********************************************************************
 *           map_anon_area
 *
 * Try to map some space with an anon mmap.
 * virtual_mutex must be held by caller.
 */
static void *map_anon_area( size_t size, int unix_prot, size_t align_mask )
{
    size_t total_size = size + align_mask + 1;
    void *ptr = anon_mmap_alloc( total_size, unix_prot );

    if (ptr == MAP_FAILED)
    {
        ERR( "anon mmap error %s, size %p, unix_prot %#x\n", strerror(errno), (void *)size, unix_prot );
        return ptr;
    }
    if ((ULONG_PTR)ptr & align_mask)
    {
        size_t extra = align_mask + 1 - ((ULONG_PTR)ptr & align_mask);
        munmap( ptr, extra );
        ptr = (char *)ptr + extra;
        total_size -= extra;
    }
    if (total_size > size) munmap( (char *)ptr + size, total_size - size );
    return ptr;
}


/***********************************************************************
 *           map_reserved_area
 *
 * Try to map some space inside a reserved area.
 * virtual_mutex must be held by caller.
 */
static void *map_reserved_area( void *limit_low, void *limit_high, size_t size, int top_down,
                                int unix_prot, size_t align_mask )
{
    void *start, *end, *ptr = NULL;
    unsigned int area;

    limit_low = (void *)ROUND_SIZE( 0, limit_low, align_mask );
    limit_high = ROUND_ADDR( limit_high, host_page_mask );

    if (top_down)
    {
        end = limit_high;
        for (area = find_mem_area( end ); end > limit_low; end = mem_area_end( --area ))
        {
            if (mem_area_state( area ) != AREA_RESERVED) continue;
            start = ROUND_ADDR( (char *)mem_area_base( area ) + align_mask, align_mask );
            if (start >= end || (char *)end - (char *)start < size) continue;
            ptr = ROUND_ADDR( (char *)end - size, align_mask );
            break;
        }
    }
    else
    {
        start = limit_low;
        for (area = find_mem_area( start ); start < limit_high; start = mem_area_base( ++area ))
        {
            if (mem_area_state( area ) != AREA_RESERVED) continue;
            start = ROUND_ADDR( (char *)start + align_mask, align_mask );
            end = min( limit_high, mem_area_end( area ));
            if (start >= end || (char *)end - (char *)start < size) continue;
            ptr = start;
            break;
        }
    }
    if (ptr && anon_mmap_fixed( ptr, size, unix_prot, 0 ) != ptr) ptr = NULL;
    return ptr;
}

/***********************************************************************
 *           alloc_reserved_area
 *
 * Allocate memory from a reserved area.
 * virtual_mutex must be held by caller.
 */
static void *alloc_reserved_area( void *limit_low, void *limit_high, size_t size, int top_down,
                                  int unix_prot, size_t align_mask )
{
#ifdef _WIN64
    const size_t reserve_size = limit_4g;
    void *ret;
    unsigned int area;

    if (size >= reserve_size) return NULL;

    if (top_down) for (;;)
    {
        static void *hint = (void *)~0ul;
        void *low = max( limit_low, high_range.start );
        void *high = min( limit_high, high_range.end );

        if (high <= low_range.end) break;
        if (high <= limit_low) break;

        if ((ret = map_reserved_area( low, min( high, hint ), size, top_down, unix_prot, align_mask )))
            return ret;
        if (high_range.end > hint &&
            (ret = map_reserved_area( low, high, size, top_down, unix_prot, align_mask )))
            return ret;

        if (limit_high < high_range.start) return NULL;
        if (limit_low >= high_range.start) return NULL;
        if ((UINT_PTR)high_range.start <= (UINT_PTR)host_addr_space_limit / 2) return NULL;

        TRACE( "reserving %p-%p\n", (char *)high_range.start - reserve_size, high_range.start );
        reserve_area( (char *)high_range.start - reserve_size, high_range.start );
        area = find_mem_area( high_range.start );
        hint = mem_area_end( area );
        high_range.start = (char *)high_range.start - reserve_size;
    }
    else for (;;)
    {
        static void *hint;
        void *low = max( limit_low, low_range.start );
        void *high = min( limit_high, low_range.end );

        if (low >= high_range.start) break;
        if (low >= limit_high) break;

        if ((ret = map_reserved_area( max( low, hint), high, size, top_down, unix_prot, align_mask )))
            return ret;
        if (low_range.start < hint &&
            (ret = map_reserved_area( low, high, size, top_down, unix_prot, align_mask )))
            return ret;

        if (limit_low > low_range.end) return NULL;
        if (limit_high <= low_range.end) return NULL;
        if ((UINT_PTR)low_range.end >= (UINT_PTR)host_addr_space_limit / 2) return NULL;

        TRACE( "reserving %p-%p\n", low_range.end, (char *)low_range.end + reserve_size );
        reserve_area( low_range.end, (char *)low_range.end + reserve_size );
        area = find_mem_area( low_range.end );
        hint = mem_area_base( area );
        low_range.end = (char *)low_range.end + reserve_size;
    }
#else
    if (top_down)
    {
        if (limit_high == user_space_limit) limit_high = high_range.end;
    }
    else
    {
        if (limit_low == address_space_start) limit_low = low_range.start;
    }
#endif
    return map_reserved_area( limit_low, limit_high, size, top_down, unix_prot, align_mask );
}


/***********************************************************************
 *           map_fixed_area
 *
 * Map a memory area at a fixed address.
 * virtual_mutex must be held by caller.
 */
static NTSTATUS map_fixed_area( void *base, size_t size, int unix_prot )
{
    unsigned int area, start_area;
    NTSTATUS status;
    char *start, *end = (char *)base + ROUND_SIZE( 0, size, host_page_mask );

    if ((UINT_PTR)base & host_page_mask) return STATUS_CONFLICTING_ADDRESSES;

    start_area = find_mem_area( base );
    for (start = base, area = start_area; start < end; start = mem_area_base( ++area ))
        if (mem_area_state( area ) == AREA_BLOCKED) return STATUS_CONFLICTING_ADDRESSES;

    for (area = start_area; (char *)mem_area_base(area) < end; area++)
    {
        if (mem_area_state( area ) != AREA_ALLOCATED) continue;
        /* if any part of the range is allocated, we need a (slower) explicit check for views */
        if (find_view_range( base, size )) return STATUS_CONFLICTING_ADDRESSES;
        break;
    }

    for (start = base, area = start_area; start < end; start = mem_area_base( ++area ))
    {
        size_t size = min( end, (char *)mem_area_end( area )) - start;

        if ((mem_area_state( area ) != AREA_FREE ?
             anon_mmap_fixed( start, size, unix_prot, 0 ) :
             anon_mmap_tryfixed( start, size, unix_prot, 0 )) == MAP_FAILED)
            goto failed;
    }
    return STATUS_SUCCESS;

failed:
    if (errno == ENOMEM)
    {
        ERR( "out of memory for %p-%p\n", base, (char *)base + size );
        status = STATUS_NO_MEMORY;
    }
    else if (errno == EEXIST) status = STATUS_CONFLICTING_ADDRESSES;
    else
    {
        ERR( "mmap error %s for %p-%p, unix_prot %#x\n",
             strerror(errno), base, (char *)base + size, unix_prot );
        status = STATUS_INVALID_PARAMETER;
    }
    unmap_area( base, start - (char *)base );
    return status;
}

/***********************************************************************
 *           map_view
 *
 * Create a view and mmap the corresponding memory area.
 * virtual_mutex must be held by caller.
 */
static NTSTATUS map_view( struct file_view **view_ret, void *base, size_t size,
                          unsigned int alloc_type, unsigned int vprot,
                          ULONG_PTR limit_low, ULONG_PTR limit_high, size_t align_mask )
{
    int top_down = alloc_type & MEM_TOP_DOWN;
    void *ptr;
    int unix_prot = get_unix_prot( vprot );
    NTSTATUS status;

    if (!align_mask) align_mask = granularity_mask;
    assert( align_mask >= granularity_mask );

    if (alloc_type & MEM_REPLACE_PLACEHOLDER)
    {
        struct file_view *view;

        if (!(view = find_view( base, 0 ))) return STATUS_INVALID_PARAMETER;
        if (view->base != base || view->size != size) return STATUS_CONFLICTING_ADDRESSES;
        if (!(view->protect & VPROT_FREE_PLACEHOLDER)) return STATUS_INVALID_PARAMETER;

        TRACE( "found view %p, size %p, protect %#x.\n", view->base, (void *)view->size, view->protect );

        if (vprot & VPROT_COMMITTED)
        {
            if (!alloc_pages_vprot( base, size )) return STATUS_NO_MEMORY;
            set_vprot( view, base, size, vprot );
        }
        view->protect = vprot | VPROT_PLACEHOLDER;
        view->gameos_write_watch = FALSE;
        if (vprot & VPROT_WRITEWATCH)
        {
            kernel_writewatch_register_range( view, base, size, TRUE );
            reset_write_watches( base, size );
        }
        *view_ret = view;
        return STATUS_SUCCESS;
    }

    if (limit_high && limit_low >= limit_high) return STATUS_INVALID_PARAMETER;

    if (use_kernel_writewatch && vprot & VPROT_WRITEWATCH)
        unix_prot = get_unix_prot( vprot & ~VPROT_WRITEWATCH );

    unix_prot &= ~PROT_EXEC;

    if (base)
    {
        if (is_beyond_limit( base, size, user_space_limit )) return STATUS_INVALID_PARAMETER;
        if (limit_low && base < (void *)limit_low) return STATUS_CONFLICTING_ADDRESSES;
        if (limit_high && is_beyond_limit( base, size, (void *)limit_high )) return STATUS_CONFLICTING_ADDRESSES;
        if (is_beyond_limit( base, size, host_addr_space_limit )) return STATUS_CONFLICTING_ADDRESSES;
        if ((status = map_fixed_area( base, size, unix_prot ))) return status;
        if (is_beyond_limit( base, size, working_set_limit )) working_set_limit = address_space_limit;
        ptr = base;
    }
    else
    {
        void *start = address_space_start;
        void *end = min( user_space_limit, host_addr_space_limit );
        size_t host_size = ROUND_SIZE( 0, size, host_page_mask );

        if (limit_low && (void *)limit_low > start) start = (void *)limit_low;
        if (limit_high && (void *)limit_high < end) end = (char *)limit_high + 1;
        if (top_down && limit_high == user_space_wow_limit) end = (char *)end - top_down_wow_offset;

        if ((ptr = alloc_reserved_area( start, end, host_size, top_down, unix_prot, align_mask )))
        {
            TRACE( "got mem in reserved area %p-%p\n", ptr, (char *)ptr + size );
        }
        else if (start > address_space_start || end < host_addr_space_limit || top_down)
        {
            if (!(ptr = alloc_free_area( start, end, host_size, top_down, unix_prot, align_mask )))
                return STATUS_NO_MEMORY;
            TRACE( "got mem in free area %p-%p\n", ptr, (char *)ptr + size );
        }
        else
        {
            if ((ptr = map_anon_area( host_size, unix_prot, align_mask )) == MAP_FAILED)
                return (errno == ENOMEM) ? STATUS_NO_MEMORY : STATUS_INVALID_PARAMETER;
            TRACE( "got mem with anon mmap %p-%p\n", ptr, (char *)ptr + size );
        }
    }
    status = create_view( view_ret, ptr, size, vprot );
    if (status != STATUS_SUCCESS) unmap_area( ptr, size );
    return status;
}


/***********************************************************************
 *           map_file_into_view
 *
 * Wrapper for mmap() to map a file into a view, falling back to read if mmap fails.
 * virtual_mutex must be held by caller.
 */
static NTSTATUS map_file_into_view( struct file_view *view, int fd, size_t start, size_t size,
                                    off_t offset, unsigned int vprot, BOOL removable )
{
    char *map_addr, *host_addr;
    size_t map_size, host_size;
    int prot = PROT_READ | PROT_WRITE;
    unsigned int flags = MAP_FIXED;

    assert( start < view->size );
    assert( start + size <= view->size );

    if (vprot & VPROT_WRITE) flags |= MAP_SHARED;
    else if (vprot & VPROT_WRITECOPY) flags |= MAP_PRIVATE;
    else
    {
        /* changes to the file are not guaranteed to be visible in read-only MAP_PRIVATE mappings,
         * but they are on Linux so we take advantage of it */
#ifdef __linux__
        flags |= MAP_PRIVATE;
#else
        flags |= MAP_SHARED;
        prot &= ~PROT_WRITE;
#endif
    }

    map_size = ROUND_SIZE( start, size, page_mask );
    map_addr = ROUND_ADDR( (char *)view->base + start, page_mask );
    host_addr = ROUND_ADDR( (char *)view->base + start, host_page_mask );
    /* last page doesn't need to be a full page */
    if (map_addr + map_size >= (char *)view->base + view->size) host_size = map_size;
    else host_size = ROUND_SIZE( 0, map_size, host_page_mask );

    /* only try mmap if media is not removable (or if we require write access),
       and if alignment is correct */
    if ((!removable || (flags & MAP_SHARED)) && host_addr == map_addr && host_size == map_size)
    {
        if (mmap( host_addr, host_size, prot, flags, fd, offset ) != MAP_FAILED)
            return STATUS_SUCCESS;

        switch (errno)
        {
        case EINVAL:  /* file offset is not page-aligned, fall back to read() */
            break;
        case ENOEXEC:
        case ENODEV:  /* filesystem doesn't support mmap(), fall back to read() */
            if (vprot & VPROT_WRITE)
            {
                ERR( "shared writable mmap not supported, broken filesystem?\n" );
                return STATUS_NOT_SUPPORTED;
            }
            break;
        case EACCES:
        case EPERM:  /* access error, fall back to read() */
            if (vprot & VPROT_WRITE) return STATUS_ACCESS_DENIED;
            break;
        default:
            ERR( "mmap error %s, range %p-%p, unix_prot %#x\n",
                 strerror(errno), map_addr, map_addr + map_size, prot );
            return STATUS_NO_MEMORY;
        }
    }

    if (vprot & VPROT_WRITE)
    {
        ERR( "unaligned shared mapping %p-%p not supported\n", map_addr, map_addr + map_size );
        return STATUS_INVALID_PARAMETER;
    }

    mprotect( map_addr, map_size, PROT_READ | PROT_WRITE );
    pread( fd, map_addr, size, offset );
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           get_committed_size
 *
 * Get the size of the committed range with equal masked vprot bytes starting at base.
 * Also return the protections for the first page.
 */
static SIZE_T get_committed_size( struct file_view *view, void *base, size_t max_size, BYTE *vprot, BYTE vprot_mask )
{
    SIZE_T offset, size;

    base = ROUND_ADDR( base, page_mask );
    offset = (char *)base - (char *)view->base;

    if (view->protect & SEC_RESERVE)
    {
        size = 0;

        SERVER_START_REQ( get_mapping_committed_range )
        {
            req->base   = wine_server_client_ptr( view->base );
            req->offset = offset;
            if (!wine_server_call( req ))
            {
                size = min( reply->size, max_size );
                if (reply->committed && alloc_pages_vprot( base, size ))
                    set_page_vprot_default( base, size, view->protect | VPROT_COMMITTED );
            }
        }
        SERVER_END_REQ;

        *vprot = get_page_vprot( base );
        if (!size || !(vprot_mask & ~VPROT_COMMITTED)) return size;
    }
    else size = min( view->size - offset, max_size );

    return get_vprot_range_size( base, size, vprot_mask, vprot );
}


/***********************************************************************
 *           decommit_pages
 *
 * Decommit some pages of a given view.
 * virtual_mutex must be held by caller.
 */
static NTSTATUS decommit_pages( struct file_view *view, char *base, size_t size )
{
    char *host_end, *host_start = (char *)ROUND_SIZE( 0, base, host_page_mask );

    if (!size)
    {
        size = view->size;
        host_end = host_start + view->size;
    }
    else host_end = ROUND_ADDR( base + size, host_page_mask );

    if (host_start < host_end)
    {
        if (view->has_phys_frames) phys_va_forget_range_locked( host_start, host_end - host_start );
        anon_mmap_fixed( host_start, host_end - host_start, PROT_NONE, 0 );
    }
    reset_page_vprot( base, size );
    if (host_start < host_end) kernel_writewatch_register_range( view, host_start, host_end - host_start, TRUE );
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           remove_pages_from_view
 *
 * Remove some pages of a given view.
 * virtual_mutex must be held by caller.
 */
static NTSTATUS remove_pages_from_view( struct file_view *view, char *base, size_t size )
{
    assert( size < view->size );

    /* The view is about to be resized, so a run cached against its old extent could
     * reach past the new end. */
    view->query_run_start = view->query_run_end = NULL;

    if (view->base != base && base + size != (char *)view->base + view->size)
    {
        struct file_view *new_view = alloc_view();

        if (!new_view)
        {
            ERR( "out of memory for %p-%p\n", base, base + size );
            return STATUS_NO_MEMORY;
        }
        new_view->base    = base + size;
        new_view->size    = (char *)view->base + view->size - (char *)new_view->base;
        new_view->protect = view->protect;
        new_view->has_phys_frames = view->has_phys_frames;
        new_view->gameos_write_watch = view->gameos_write_watch;

        unregister_view( view );
        view->size = base - (char *)view->base;
        register_view( view );
        register_view( new_view );

        VIRTUAL_DEBUG_DUMP_VIEW( view );
        VIRTUAL_DEBUG_DUMP_VIEW( new_view );
    }
    else
    {
        unregister_view( view );
        if (view->base == base)
        {
            view->base = base + size;
            view->size -= size;
        }
        else view->size = base - (char *)view->base;

        register_view( view );
        VIRTUAL_DEBUG_DUMP_VIEW( view );
    }
    if (view->has_phys_frames) phys_va_forget_range_locked( base, size );
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           free_pages_preserve_placeholder
 *
 * Turn pages of a given view into a placeholder.
 * virtual_mutex must be held by caller.
 */
static NTSTATUS free_pages_preserve_placeholder( struct file_view *view, char *base, size_t size )
{
    NTSTATUS status;

    if (!size) return STATUS_INVALID_PARAMETER_3;
    if (!(view->protect & VPROT_PLACEHOLDER)) return STATUS_CONFLICTING_ADDRESSES;
    if (view->protect & VPROT_FREE_PLACEHOLDER && size == view->size) return STATUS_CONFLICTING_ADDRESSES;

    if (size < view->size)
    {
        if ((UINT_PTR)base & host_page_mask ||
            ((size & host_page_mask) && base + size != (char *)view->base + view->size))
        {
            ERR( "unaligned partial free %p-%p\n", base, base + size );
            return STATUS_CONFLICTING_ADDRESSES;
        }

        status = remove_pages_from_view( view, base, size );
        if (status) return status;

        status = create_view( &view, base, size, VPROT_PLACEHOLDER | VPROT_FREE_PLACEHOLDER );
        if (status) return status;
    }

    if (view->has_phys_frames) phys_va_forget_range_locked( view->base, view->size );
    forget_watch_view( view );
    view->protect = VPROT_PLACEHOLDER | VPROT_FREE_PLACEHOLDER;
    view->gameos_write_watch = FALSE;
    reset_page_vprot( view->base, view->size );
    anon_mmap_fixed( view->base, ROUND_SIZE( 0, view->size, host_page_mask ), PROT_NONE, 0 );
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           free_pages
 *
 * Free some pages of a given view.
 * virtual_mutex must be held by caller.
 */
static NTSTATUS free_pages( struct file_view *view, char *base, size_t size )
{
    char *host_base = (char *)ROUND_SIZE( 0, base, host_page_mask );
    char *host_end = base + size;
    NTSTATUS status;

    if (size == view->size)
    {
        assert( base == view->base );
        delete_view( view );
        return STATUS_SUCCESS;
    }

    /* new view needs to start on page boundary */

    if (view->base == base)  /* shrink from the start */
    {
        if (size & host_page_mask)
        {
            ERR( "unaligned partial free %p-%p\n", base, base + size );
            return STATUS_CONFLICTING_ADDRESSES;
        }
    }
    else if (base + size < (char *)view->base + view->size)  /* create a hole */
    {
        if ((UINT_PTR)(base + size) & host_page_mask)
        {
            ERR( "unaligned partial free %p-%p\n", base, base + size );
            return STATUS_CONFLICTING_ADDRESSES;
        }
    }

    status = remove_pages_from_view( view, base, size );
    if (!status)
    {
        reset_page_vprot( base, size );
        if (view->protect & VPROT_ARM64EC) clear_arm64ec_range( base, size );
        if (host_base < host_end) unmap_area( host_base, host_end - host_base );
    }
    return status;
}


/***********************************************************************
 *           coalesce_placeholders
 *
 * Coalesce placeholder views.
 * virtual_mutex must be held by caller.
 */
static NTSTATUS coalesce_placeholders( struct file_view *view, char *base, size_t size )
{
    struct rb_entry *next;
    struct file_view *curr_view, *next_view;
    unsigned int i, view_count = 0;
    size_t views_size = 0;

    if (!size) return STATUS_INVALID_PARAMETER_3;
    if (base != view->base) return STATUS_CONFLICTING_ADDRESSES;

    curr_view = view;
    while (curr_view->protect & VPROT_FREE_PLACEHOLDER)
    {
        ++view_count;
        views_size += curr_view->size;
        if (views_size >= size) break;
        if (!(next = rb_next( &curr_view->entry ))) break;
        next_view = RB_ENTRY_VALUE( next, struct file_view, entry );
        if ((char *)curr_view->base + curr_view->size != next_view->base) break;
        curr_view = next_view;
    }

    if (view_count < 2 || size != views_size) return STATUS_CONFLICTING_ADDRESSES;

    for (i = 1; i < view_count; ++i)
    {
        curr_view = RB_ENTRY_VALUE( rb_next( &view->entry ), struct file_view, entry );
        unregister_view( curr_view );
        free_view( curr_view );
    }

    unregister_view( view );
    view->query_run_start = view->query_run_end = NULL;
    view->size = views_size;
    register_view( view );

    VIRTUAL_DEBUG_DUMP_VIEW( view );

    return STATUS_SUCCESS;
}


/***********************************************************************
 *           allocate_dos_memory
 *
 * Allocate the DOS memory range.
 */
static NTSTATUS allocate_dos_memory( struct file_view **view, unsigned int vprot )
{
    size_t size;
    void *addr = NULL;
    void * const low_64k = (void *)0x10000;
    const size_t dosmem_size = 0x110000;
    int unix_prot = get_unix_prot( vprot ) & ~PROT_EXEC;

    /* check without the first 64K */

    if (map_fixed_area( low_64k, dosmem_size - 0x10000, unix_prot ))
    {
        TRACE( "failed to allocate DOS area at 64K\n" );
        return map_view( view, NULL, dosmem_size, 0, vprot, 0, 0, 0 );
    }

    /* now try to allocate the low 64K too */

    if (dos_space_start == low_64k)
    {
        addr = anon_mmap_tryfixed( (void *)host_page_size, 0x10000 - host_page_size, unix_prot, 0 );
        if (addr != MAP_FAILED) dos_space_start = addr;
        else TRACE( "failed to map low 64K range\n" );
    }
    if (dos_space_start == (void *)host_page_size)
    {
        if (!anon_mmap_fixed( NULL, host_page_size, unix_prot, 0 )) dos_space_start = NULL;
        else TRACE( "failed to map page 0\n" );
    }
    if (!dos_space_start) TRACE( "successfully mapped low 64K range\n" );

    /* now reserve the whole range */

    size = (char *)dosmem_size - (char *)dos_space_start;
    anon_mmap_fixed( dos_space_start, size, unix_prot, 0 );
    return create_view( view, dos_space_start, size, vprot );
}


/***********************************************************************
 *           map_pe_header
 *
 * Map the header of a PE file into memory.
 */
static NTSTATUS map_pe_header( void *ptr, size_t size, size_t map_size, int fd, BOOL *removable )
{
    if (!size) return STATUS_INVALID_IMAGE_FORMAT;

    map_size &= ~host_page_mask;

    if (!*removable && map_size)
    {
        if (mmap( ptr, map_size, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE, fd, 0 ) != MAP_FAILED)
        {
            if (size > map_size) pread( fd, (char *)ptr + map_size, size - map_size, map_size );
            return STATUS_SUCCESS;
        }
        switch (errno)
        {
        case EPERM:
        case EACCES:
            WARN( "noexec file system, falling back to read\n" );
            break;
        case ENOEXEC:
        case ENODEV:
            WARN( "file system doesn't support mmap, falling back to read\n" );
            break;
        default:
            ERR( "mmap error %s, range %p-%p\n", strerror(errno), ptr, (char *)ptr + size );
            return STATUS_NO_MEMORY;
        }
        *removable = TRUE;
    }
    pread( fd, ptr, size, 0 );
    return STATUS_SUCCESS;  /* page protections will be updated later */
}

/***********************************************************************
 *           get_host_addr_space_limit
 */
static void *get_host_addr_space_limit(void)
{
#ifdef __APPLE__
    /* See MACH_VM_MAX_ADDRESS_RAW in xnu osfmk/mach/arm/vm_param.h */
    return (void *)0x7ffffe000000;
#elif defined _WIN64
    UINT_PTR addr = (UINT_PTR)1 << 63;

    while (addr >> 32)
    {
        void *ret = mmap( (void *)addr, host_page_size, PROT_NONE,
                          MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANON, -1, 0 );
        if (ret != MAP_FAILED)
        {
            munmap( ret, host_page_size );
            if (ret >= (void *)addr) break;
        }
        else if (errno == EEXIST) break;
        addr >>= 1;
    }
    return (void *)((addr << 1) - (granularity_mask + 1));
#else
    if (__builtin_frame_address(0) < address_space_limit)
    {
        void *ret = anon_mmap_tryfixed( address_space_limit, host_page_size, PROT_NONE, MAP_NORESERVE );
        if (ret == MAP_FAILED && errno != EEXIST) return address_space_limit;
    }
    /* assume 4G space (and make sure that the last block is not available) */
    address_space_limit = (void *)0xffff0000;
    anon_mmap_tryfixed( address_space_limit, host_page_size, PROT_NONE, MAP_NORESERVE );
    return address_space_limit;
#endif
}

/***********************************************************************
 *           is_write_exec_disallowed
 */
static BOOL is_write_exec_disallowed( void *addr )
{
    if (mprotect( addr, host_page_size, PROT_READ | PROT_WRITE | PROT_EXEC ))
    {
        if (errno != EACCES) return FALSE;
        TRACE( "W^X detected, enabling workarounds\n" );
        return TRUE;
    }
    mprotect( addr, host_page_size, PROT_READ | PROT_WRITE );
    return FALSE;
}

#ifdef __aarch64__

/***********************************************************************
 *           is_emulated_code
 */
BOOL is_emulated_code( ULONG_PTR ptr )
{
    const UINT64 *map = arm64ec_view->base;
    ULONG_PTR page = ptr / page_size;
    if (!is_arm64ec() || ptr >= (ULONG_PTR)user_space_limit) return FALSE;
    return !((map[page / 64] >> (page & 63)) & 1);
}


/***********************************************************************
 *           alloc_arm64ec_map
 */
static void alloc_arm64ec_map(void)
{
    unsigned int status;
    SIZE_T size = ((ULONG_PTR)address_space_limit + page_size) >> (page_shift + 3);  /* one bit per page */

    size = ROUND_SIZE( 0, size, host_page_mask );
    status = map_view( &arm64ec_view, NULL, size, MEM_TOP_DOWN, VPROT_READ | VPROT_COMMITTED, 0, 0, 0 );
    if (status)
    {
        ERR( "failed to allocate ARM64EC map: %08x\n", status );
        exit(1);
    }
    if (peb) peb->EcCodeBitMap = arm64ec_view->base;
}


/***********************************************************************
 *           update_arm64ec_ranges
 */
static void update_arm64ec_ranges( struct file_view *view, IMAGE_NT_HEADERS *nt,
                                   const IMAGE_DATA_DIRECTORY *dir, UINT *entry_point )
{
    const IMAGE_ARM64EC_METADATA *metadata;
    const IMAGE_CHPE_RANGE_ENTRY *map;
    char *base = view->base;
    const IMAGE_LOAD_CONFIG_DIRECTORY *cfg = (void *)(base + dir->VirtualAddress);
    ULONG i, size = min( dir->Size, cfg->Size );

    if (size <= offsetof( IMAGE_LOAD_CONFIG_DIRECTORY, CHPEMetadataPointer )) return;
    if (!cfg->CHPEMetadataPointer) return;
    if (!arm64ec_view) alloc_arm64ec_map();
    commit_arm64ec_map( view );
    metadata = (void *)(base + (cfg->CHPEMetadataPointer - nt->OptionalHeader.ImageBase));
    *entry_point = redirect_arm64ec_rva( base, nt->OptionalHeader.AddressOfEntryPoint, metadata );
    if (!metadata->CodeMap) return;
    map = (void *)(base + metadata->CodeMap);

    for (i = 0; i < metadata->CodeMapCount; i++)
    {
        if ((map[i].StartOffset & 0x3) != 1 /* arm64ec */) continue;
        set_arm64ec_range( base + (map[i].StartOffset & ~3), map[i].Length );
    }
}


/***********************************************************************
 *           apply_arm64x_relocations
 */
static void apply_arm64x_relocations( char *base, const IMAGE_BASE_RELOCATION *reloc, size_t size )
{
    const IMAGE_BASE_RELOCATION *reloc_end = (const IMAGE_BASE_RELOCATION *)((const char *)reloc + size);

    while (reloc < reloc_end - 1 && reloc->SizeOfBlock)
    {
        const USHORT *rel = (const USHORT *)(reloc + 1);
        const USHORT *rel_end = (const USHORT *)reloc + reloc->SizeOfBlock / sizeof(USHORT);
        char *page = base + reloc->VirtualAddress;

        while (rel < rel_end && *rel)
        {
            USHORT offset = *rel & 0xfff;
            USHORT type = (*rel >> 12) & 3;
            USHORT arg = *rel >> 14;
            int val;
            rel++;
            switch (type)
            {
            case IMAGE_DVRT_ARM64X_FIXUP_TYPE_ZEROFILL:
                memset( page + offset, 0, 1 << arg );
                break;
            case IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE:
                memcpy( page + offset, rel, 1 << arg );
                rel += (1 << arg) / sizeof(USHORT);
                break;
            case IMAGE_DVRT_ARM64X_FIXUP_TYPE_DELTA:
                val = (unsigned int)*rel++ * ((arg & 2) ? 8 : 4);
                if (arg & 1) val = -val;
                *(int *)(page + offset) += val;
                break;
            }
        }
        reloc = (const IMAGE_BASE_RELOCATION *)rel_end;
    }
}


/***********************************************************************
 *           update_arm64x_mapping
 */
static void update_arm64x_mapping( struct file_view *view, IMAGE_NT_HEADERS *nt,
                                   const IMAGE_DATA_DIRECTORY *dir, IMAGE_SECTION_HEADER *sections )
{
    const IMAGE_DYNAMIC_RELOCATION_TABLE *table;
    const char *ptr, *end;
    char *base = view->base;
    const IMAGE_LOAD_CONFIG_DIRECTORY *cfg = (void *)(base + dir->VirtualAddress);
    ULONG sec, offset, size = min( dir->Size, cfg->Size );

    if (size <= offsetof( IMAGE_LOAD_CONFIG_DIRECTORY, DynamicValueRelocTableSection )) return;
    offset = cfg->DynamicValueRelocTableOffset;
    sec = cfg->DynamicValueRelocTableSection;
    if (!sec || sec > nt->FileHeader.NumberOfSections) return;
    if (offset >= sections[sec - 1].Misc.VirtualSize) return;
    table = (const IMAGE_DYNAMIC_RELOCATION_TABLE *)(base + sections[sec - 1].VirtualAddress + offset);
    ptr = (const char *)(table + 1);
    end = ptr + table->Size;
    switch (table->Version)
    {
    case 1:
        while (ptr < end)
        {
            const IMAGE_DYNAMIC_RELOCATION64 *dyn = (const IMAGE_DYNAMIC_RELOCATION64 *)ptr;
            if (dyn->Symbol == IMAGE_DYNAMIC_RELOCATION_ARM64X)
            {
                apply_arm64x_relocations( base, (const IMAGE_BASE_RELOCATION *)(dyn + 1),
                                          dyn->BaseRelocSize );
                break;
            }
            ptr += sizeof(*dyn) + dyn->BaseRelocSize;
        }
        break;
    case 2:
        while (ptr < end)
        {
            const IMAGE_DYNAMIC_RELOCATION64_V2 *dyn = (const IMAGE_DYNAMIC_RELOCATION64_V2 *)ptr;
            if (dyn->Symbol == IMAGE_DYNAMIC_RELOCATION_ARM64X)
            {
                apply_arm64x_relocations( base, (const IMAGE_BASE_RELOCATION *)(dyn + 1),
                                          dyn->FixupInfoSize );
                break;
            }
            ptr += dyn->HeaderSize + dyn->FixupInfoSize;
        }
        break;
    default:
        FIXME( "unsupported version %u\n", table->Version );
        break;
    }
}

#endif  /* __aarch64__ */

/***********************************************************************
 *           get_data_dir
 */
static IMAGE_DATA_DIRECTORY *get_data_dir( IMAGE_NT_HEADERS *nt, SIZE_T total_size, ULONG dir )
{
    IMAGE_DATA_DIRECTORY *data;

    switch (nt->OptionalHeader.Magic)
    {
    case IMAGE_NT_OPTIONAL_HDR64_MAGIC:
        if (dir >= ((IMAGE_NT_HEADERS64 *)nt)->OptionalHeader.NumberOfRvaAndSizes) return NULL;
        data = &((IMAGE_NT_HEADERS64 *)nt)->OptionalHeader.DataDirectory[dir];
        break;
    case IMAGE_NT_OPTIONAL_HDR32_MAGIC:
        if (dir >= ((IMAGE_NT_HEADERS32 *)nt)->OptionalHeader.NumberOfRvaAndSizes) return NULL;
        data = &((IMAGE_NT_HEADERS32 *)nt)->OptionalHeader.DataDirectory[dir];
        break;
    default:
        return NULL;
    }
    if (!data->Size) return NULL;
    if (!data->VirtualAddress) return NULL;
    if (data->VirtualAddress >= total_size) return NULL;
    if (data->Size > total_size - data->VirtualAddress) return NULL;
    return data;
}


/***********************************************************************
 *           process_relocation_block
 *
 * Reimplementation of LdrProcessRelocationBlock.
 */
static IMAGE_BASE_RELOCATION *process_relocation_block( char *page, IMAGE_BASE_RELOCATION *rel,
                                                        INT_PTR delta )
{
    USHORT *reloc = (USHORT *)(rel + 1);
    unsigned int count;

    for (count = (rel->SizeOfBlock - sizeof(*rel)) / sizeof(USHORT); count; count--, reloc++)
    {
        USHORT offset = *reloc & 0xfff;
        switch (*reloc >> 12)
        {
        case IMAGE_REL_BASED_ABSOLUTE:
            break;
        case IMAGE_REL_BASED_HIGH:
            *(short *)(page + offset) += HIWORD(delta);
            break;
        case IMAGE_REL_BASED_LOW:
            *(short *)(page + offset) += LOWORD(delta);
            break;
        case IMAGE_REL_BASED_HIGHLOW:
            *(int *)(page + offset) += delta;
            break;
        case IMAGE_REL_BASED_DIR64:
            *(INT64 *)(page + offset) += delta;
            break;
        case IMAGE_REL_BASED_THUMB_MOV32:
        {
            DWORD *inst = (DWORD *)(page + offset);
            WORD lo = ((inst[0] << 1) & 0x0800) + ((inst[0] << 12) & 0xf000) +
                      ((inst[0] >> 20) & 0x0700) + ((inst[0] >> 16) & 0x00ff);
            WORD hi = ((inst[1] << 1) & 0x0800) + ((inst[1] << 12) & 0xf000) +
                      ((inst[1] >> 20) & 0x0700) + ((inst[1] >> 16) & 0x00ff);
            DWORD imm = MAKELONG( lo, hi ) + delta;

            lo = LOWORD( imm );
            hi = HIWORD( imm );
            inst[0] = (inst[0] & 0x8f00fbf0) + ((lo >> 1) & 0x0400) + ((lo >> 12) & 0x000f) +
                                               ((lo << 20) & 0x70000000) + ((lo << 16) & 0xff0000);
            inst[1] = (inst[1] & 0x8f00fbf0) + ((hi >> 1) & 0x0400) + ((hi >> 12) & 0x000f) +
                                               ((hi << 20) & 0x70000000) + ((hi << 16) & 0xff0000);
            break;
        }
        default:
            FIXME( "Unknown/unsupported relocation %x\n", *reloc );
            return NULL;
        }
    }
    return (IMAGE_BASE_RELOCATION *)reloc;  /* return address of next block */
}


/***********************************************************************
 *           map_image_into_view
 *
 * Map an executable (PE format) image into an existing view.
 * virtual_mutex must be held by caller.
 */
static NTSTATUS map_image_into_view( struct file_view *view, const UNICODE_STRING *nt_name, int fd,
                                     struct pe_image_info *image_info, USHORT machine,
                                     int shared_fd, BOOL removable )
{
    IMAGE_DOS_HEADER *dos;
    IMAGE_NT_HEADERS *nt;
    IMAGE_SECTION_HEADER *sections = NULL, *sec;
    IMAGE_DATA_DIRECTORY *imports, *dir;
    NTSTATUS status = STATUS_CONFLICTING_ADDRESSES;
    int i;
    off_t pos;
    struct stat st;
    char *header_end;
    char *ptr = view->base;
    SIZE_T header_size, header_map_size, total_size = view->size;
    SIZE_T align_mask = max( image_info->alignment - 1, page_mask );
    INT_PTR delta;

    TRACE_(module)( "mapping PE file %s at %p-%p\n", debugstr_us(nt_name), ptr, ptr + total_size );

    /* map the header */

    fstat( fd, &st );
    header_size = min( image_info->header_size, st.st_size );
    header_map_size = min( image_info->header_map_size, ROUND_SIZE( 0, st.st_size, host_page_mask ));
    if ((status = map_pe_header( view->base, header_size, header_map_size, fd, &removable )))
        return status;

    status = STATUS_INVALID_IMAGE_FORMAT;  /* generic error */
    dos = (IMAGE_DOS_HEADER *)ptr;
    nt = (IMAGE_NT_HEADERS *)(ptr + dos->e_lfanew);
    header_end = ptr + ROUND_SIZE( 0, header_size, align_mask );
    memset( ptr + header_size, 0, header_end - (ptr + header_size) );
    if ((char *)(nt + 1) > header_end) return status;
    sec = IMAGE_FIRST_SECTION( nt );
    if ((char *)(sec + nt->FileHeader.NumberOfSections) > header_end) return status;
    if ((char *)(sec + nt->FileHeader.NumberOfSections) > ptr + image_info->header_map_size)
    {
        /* copy section data since it will get overwritten by a section mapping */
        if (!(sections = malloc( sizeof(*sections) * nt->FileHeader.NumberOfSections )))
            return STATUS_NO_MEMORY;
        memcpy( sections, sec, sizeof(*sections) * nt->FileHeader.NumberOfSections );
        sec = sections;
    }
    imports = get_data_dir( nt, total_size, IMAGE_DIRECTORY_ENTRY_IMPORT );

    /* check for non page-aligned binary */

    if (image_info->image_flags & IMAGE_FLAGS_ImageMappedFlat)
    {
        /* unaligned sections, this happens for native subsystem binaries */
        /* in that case Windows simply maps in the whole file */

        total_size = min( total_size, ROUND_SIZE( 0, st.st_size, page_mask ));
        if (map_file_into_view( view, fd, 0, total_size, 0, VPROT_COMMITTED | VPROT_READ | VPROT_WRITECOPY,
                                removable ) != STATUS_SUCCESS) goto done;

        /* check that all sections are loaded at the right offset */
        if (nt->OptionalHeader.FileAlignment != nt->OptionalHeader.SectionAlignment) goto done;
        for (i = 0; i < nt->FileHeader.NumberOfSections; i++)
        {
            if (sec[i].VirtualAddress != sec[i].PointerToRawData)
                goto done;  /* Windows refuses to load in that case too */
        }

        /* set the image protections */
        set_vprot( view, ptr, total_size, VPROT_COMMITTED | VPROT_READ | VPROT_WRITECOPY | VPROT_EXEC );

        /* no relocations are performed on non page-aligned binaries */
        status = STATUS_SUCCESS;
        goto done;
    }


    /* map all the sections */

    for (i = pos = 0; i < nt->FileHeader.NumberOfSections; i++)
    {
        static const SIZE_T sector_align = 0x1ff;
        SIZE_T map_size, file_start, file_size, end;

        if (!sec[i].Misc.VirtualSize)
            map_size = ROUND_SIZE( 0, sec[i].SizeOfRawData, align_mask );
        else
            map_size = ROUND_SIZE( 0, sec[i].Misc.VirtualSize, align_mask );

        /* file positions are rounded to sector boundaries regardless of OptionalHeader.FileAlignment */
        file_start = sec[i].PointerToRawData & ~sector_align;
        file_size = ROUND_SIZE( sec[i].PointerToRawData, sec[i].SizeOfRawData, sector_align );
        if (file_size > map_size) file_size = map_size;

        /* a few sanity checks */
        end = sec[i].VirtualAddress + ROUND_SIZE( sec[i].VirtualAddress, map_size, align_mask );
        if (sec[i].VirtualAddress > total_size || end > total_size || end < sec[i].VirtualAddress)
        {
            WARN_(module)( "%s section %.8s too large (%x+%lx/%lx)\n",
                           debugstr_us(nt_name), sec[i].Name, sec[i].VirtualAddress, map_size, total_size );
            goto done;
        }

        if ((sec[i].Characteristics & IMAGE_SCN_MEM_SHARED) &&
            (sec[i].Characteristics & IMAGE_SCN_MEM_WRITE))
        {
            TRACE_(module)( "%s mapping shared section %.8s at %p off %x (%x) size %lx (%lx) flags %x\n",
                            debugstr_us(nt_name), sec[i].Name, ptr + sec[i].VirtualAddress,
                            sec[i].PointerToRawData, (int)pos, file_size, map_size,
                            sec[i].Characteristics );
            if (map_file_into_view( view, shared_fd, sec[i].VirtualAddress, map_size, pos,
                                    VPROT_COMMITTED | VPROT_READ | VPROT_WRITE, FALSE ) != STATUS_SUCCESS)
            {
                ERR_(module)( "Could not map %s shared section %.8s\n", debugstr_us(nt_name), sec[i].Name );
                goto done;
            }

            /* check if the import directory falls inside this section */
            if (imports && imports->VirtualAddress >= sec[i].VirtualAddress &&
                imports->VirtualAddress < sec[i].VirtualAddress + map_size)
            {
                UINT_PTR base = imports->VirtualAddress & ~host_page_mask;
                UINT_PTR end = base + ROUND_SIZE( imports->VirtualAddress, imports->Size, host_page_mask );
                if (end > sec[i].VirtualAddress + map_size) end = sec[i].VirtualAddress + map_size;
                if (end > base)
                    map_file_into_view( view, shared_fd, base, end - base,
                                        pos + (base - sec[i].VirtualAddress),
                                        VPROT_COMMITTED | VPROT_READ | VPROT_WRITECOPY, FALSE );
            }
            pos += map_size;
            continue;
        }

        TRACE_(module)( "mapping %s section %.8s at %p off %x size %x virt %x flags %x\n",
                        debugstr_us(nt_name), sec[i].Name, ptr + sec[i].VirtualAddress,
                        sec[i].PointerToRawData, sec[i].SizeOfRawData,
                        sec[i].Misc.VirtualSize, sec[i].Characteristics );

        if (!sec[i].PointerToRawData || !file_size) continue;

        /* Note: if the section is not aligned properly map_file_into_view will magically
         *       fall back to read(), so we don't need to check anything here.
         */
        end = file_start + file_size;
        if (sec[i].PointerToRawData >= st.st_size ||
            end > ((st.st_size + sector_align) & ~sector_align) ||
            end < file_start ||
            map_file_into_view( view, fd, sec[i].VirtualAddress, file_size, file_start,
                                VPROT_COMMITTED | VPROT_READ | VPROT_WRITECOPY,
                                removable ) != STATUS_SUCCESS)
        {
            ERR_(module)( "Could not map %s section %.8s, file probably truncated\n",
                          debugstr_us(nt_name), sec[i].Name );
            goto done;
        }

        if (file_size & align_mask)
        {
            end = ROUND_SIZE( 0, file_size, align_mask );
            if (end > map_size) end = map_size;
            TRACE_(module)("clearing %p - %p\n",
                           ptr + sec[i].VirtualAddress + file_size,
                           ptr + sec[i].VirtualAddress + end );
            memset( ptr + sec[i].VirtualAddress + file_size, 0, end - file_size );
        }
    }

#ifdef __aarch64__
    if ((dir = get_data_dir( nt, total_size, IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG )))
    {
        if (image_info->machine == IMAGE_FILE_MACHINE_ARM64 &&
            (machine == IMAGE_FILE_MACHINE_AMD64 ||
             (!machine && main_image_info.Machine == IMAGE_FILE_MACHINE_AMD64)))
        {
            update_arm64x_mapping( view, nt, dir, sec );
            /* reload changed machine from NT header */
            image_info->machine = nt->FileHeader.Machine;
        }
        if (image_info->machine == IMAGE_FILE_MACHINE_AMD64)
            update_arm64ec_ranges( view, nt, dir, &image_info->entry_point );
    }
#endif
    if (machine && machine != nt->FileHeader.Machine)
    {
        status = STATUS_NOT_SUPPORTED;
        goto done;
    }

    /* relocate to dynamic base */

    if (image_info->map_addr && (delta = image_info->map_addr - image_info->base))
    {
        TRACE_(module)( "relocating %s dynamic base %lx -> %lx mapped at %p\n", debugstr_us(nt_name),
                        (ULONG_PTR)image_info->base, (ULONG_PTR)image_info->map_addr, ptr );

        if (nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC)
            ((IMAGE_NT_HEADERS64 *)nt)->OptionalHeader.ImageBase = image_info->map_addr;
        else
            ((IMAGE_NT_HEADERS32 *)nt)->OptionalHeader.ImageBase = image_info->map_addr;

        if ((dir = get_data_dir( nt, total_size, IMAGE_DIRECTORY_ENTRY_BASERELOC )))
        {
            IMAGE_BASE_RELOCATION *rel = (IMAGE_BASE_RELOCATION *)(ptr + dir->VirtualAddress);
            IMAGE_BASE_RELOCATION *end = (IMAGE_BASE_RELOCATION *)((char *)rel + dir->Size);

            while (rel && rel < end - 1 && rel->SizeOfBlock && rel->VirtualAddress < total_size)
                rel = process_relocation_block( ptr + rel->VirtualAddress, rel, delta );
        }
    }

    /* set the image protections */

    set_vprot( view, ptr, ROUND_SIZE( 0, header_size, align_mask ), VPROT_COMMITTED | VPROT_READ );

    for (i = 0; i < nt->FileHeader.NumberOfSections; i++)
    {
        SIZE_T size;
        BYTE vprot = VPROT_COMMITTED;

        if (sec[i].Misc.VirtualSize)
            size = ROUND_SIZE( sec[i].VirtualAddress, sec[i].Misc.VirtualSize, align_mask );
        else
            size = ROUND_SIZE( sec[i].VirtualAddress, sec[i].SizeOfRawData, align_mask );

        if (sec[i].Characteristics & IMAGE_SCN_MEM_READ)    vprot |= VPROT_READ;
        if (sec[i].Characteristics & IMAGE_SCN_MEM_WRITE)   vprot |= VPROT_WRITECOPY;
        if (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) vprot |= VPROT_EXEC;

        if (!set_vprot( view, ptr + sec[i].VirtualAddress, size, vprot ) && (vprot & VPROT_EXEC))
            ERR( "failed to set %08x protection on %s section %.8s, noexec filesystem?\n",
                 sec[i].Characteristics, debugstr_us(nt_name), sec[i].Name );
    }

#ifdef VALGRIND_LOAD_PDB_DEBUGINFO
    VALGRIND_LOAD_PDB_DEBUGINFO(fd, ptr, total_size, ptr - (char *)wine_server_get_ptr( image_info->base ));
#endif
    status = STATUS_SUCCESS;

done:
    free( sections );
    return status;
}


/***********************************************************************
 *             free_pe_mapping_info
 */
static void free_pe_mapping_info( struct pe_mapping_info *info )
{
    if (info->shared_file) NtClose( info->shared_file );
    free( info );
}


/***********************************************************************
 *             get_mapping_info
 */
static unsigned int get_mapping_info( HANDLE handle, ACCESS_MASK access, unsigned int *sec_flags,
                                      mem_size_t *full_size, struct pe_mapping_info **info_ret )
{
    struct pe_mapping_info *info;
    SIZE_T total, size = 2048;
    unsigned int status;

    *info_ret = NULL;
    for (;;)
    {
        if (!(info = malloc( offsetof(struct pe_mapping_info, image) + size ))) return STATUS_NO_MEMORY;

        SERVER_START_REQ( get_mapping_info )
        {
            req->handle = wine_server_obj_handle( handle );
            req->access = access;
            wine_server_set_reply( req, &info->image, size );
            status = wine_server_call( req );
            *sec_flags   = reply->flags;
            *full_size   = reply->size;
            total        = reply->total;
            info->shared_file = wine_server_ptr_handle( reply->shared_file );
            info->version_len = reply->ver_len;
            info->nt_name.Length = info->nt_name.MaximumLength = reply->name_len;
        }
        SERVER_END_REQ;
        if (!status && total <= size) break;
        free_pe_mapping_info( info );
        if (status) return status;
        size = total;
    }

    if (total)
    {
        info->version_res     = info->data;
        info->nt_name.Buffer  = (WCHAR *)(info->data + info->version_len);
        info->exp_name.Buffer = info->data + info->version_len + info->nt_name.Length;
        info->exp_name.Length = total - sizeof(info->image) - info->version_len - info->nt_name.Length;
        info->exp_name.MaximumLength = info->exp_name.Length;
        *info_ret = info;
    }
    else free_pe_mapping_info( info );

    return STATUS_SUCCESS;
}


/***********************************************************************
 *             map_image_view
 *
 * Map a view for a PE image at an appropriate address.
 */
static NTSTATUS map_image_view( struct file_view **view_ret, struct pe_image_info *image_info, SIZE_T size,
                                ULONG_PTR limit_low, ULONG_PTR limit_high, ULONG alloc_type )
{
    unsigned int vprot = SEC_IMAGE | SEC_FILE | VPROT_COMMITTED | VPROT_READ | VPROT_EXEC | VPROT_WRITECOPY;
    client_ptr_t base;
    NTSTATUS status;

    limit_low = max( limit_low, (ULONG_PTR)address_space_start );  /* make sure the DOS area remains free */
    if (!limit_high) limit_high = (ULONG_PTR)user_space_limit;

    /* first try the specified base */

    if (!(base = image_info->map_addr))
    {
        switch (mitigation_options[0] & PROCESS_CREATION_MITIGATION_POLICY_FORCE_RELOCATE_IMAGES_MASK)
        {
        case PROCESS_CREATION_MITIGATION_POLICY_FORCE_RELOCATE_IMAGES_ALWAYS_ON:
            if ((image_info->image_charact & IMAGE_FILE_RELOCS_STRIPPED) &&
                (image_info->contains_code ||
                 !(main_image_info.ImageFlags & IMAGE_FLAGS_ImageDynamicallyRelocated)))
                base = image_info->base;
            break;
        case PROCESS_CREATION_MITIGATION_POLICY_FORCE_RELOCATE_IMAGES_ALWAYS_ON_REQ_RELOCS:
            if (image_info->image_charact & IMAGE_FILE_RELOCS_STRIPPED)
                return STATUS_ILLEGAL_DLL_RELOCATION;
            break;
        case PROCESS_CREATION_MITIGATION_POLICY_FORCE_RELOCATE_IMAGES_ALWAYS_OFF:
            base = image_info->base;
            break;
        default:
            if ((image_info->image_charact & IMAGE_FILE_RELOCS_STRIPPED) ||
                !(image_info->dll_charact & IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE) ||
                image_info->contains_code ||
                !(main_image_info.ImageFlags & IMAGE_FLAGS_ImageDynamicallyRelocated))
                base = image_info->base;
            break;
        }
    }
    if (base && (ULONG_PTR)base == base)
    {
        status = map_view( view_ret, wine_server_get_ptr( base ), size,
                           alloc_type, vprot, limit_low, limit_high, 0 );
        if (!status) return status;
    }

    /* then some appropriate address range */

    if (image_info->base < limit_4g)
    {
        ULONG_PTR end = min( limit_4g - 1, get_wow_user_space_limit() );
        if (limit_low < end && end < limit_high)
        {
            status = map_view( view_ret, NULL, size, 0, vprot, limit_low, end, 0 );
            if (!status) return status;
        }
    }

    /* then any suitable address */

    return map_view( view_ret, NULL, size, 0, vprot, limit_low, limit_high, 0 );
}


/***********************************************************************
 *             virtual_map_image
 *
 * Map a PE image section into memory.
 */
static NTSTATUS virtual_map_image( HANDLE mapping, void **addr_ptr, SIZE_T *size_ptr,
                                   ULONG_PTR limit_low, ULONG_PTR limit_high, ULONG alloc_type,
                                   struct pe_mapping_info *pe_mapping, USHORT machine,
                                   BOOL is_builtin, off_t offset)
{
    int unix_fd = -1, needs_close;
    int shared_fd = -1, shared_needs_close = 0;
    SIZE_T size = pe_mapping->image.map_size;
    struct file_view *view;
    unsigned int status;
    sigset_t sigset;

    if (offset >= size)
        return STATUS_INVALID_PARAMETER;

    if ((status = server_get_unix_fd( mapping, 0, &unix_fd, &needs_close, NULL, NULL )))
        return status;

    if (pe_mapping->shared_file &&
        ((status = server_get_unix_fd( pe_mapping->shared_file, FILE_READ_DATA|FILE_WRITE_DATA,
                                       &shared_fd, &shared_needs_close, NULL, NULL ))))
    {
        if (needs_close) close( unix_fd );
        return status;
    }

    if (!pe_mapping->image.map_addr &&
        (pe_mapping->image.image_flags & IMAGE_FLAGS_ImageDynamicallyRelocated))
    {
        SERVER_START_REQ( get_image_map_address )
        {
            req->handle = wine_server_obj_handle( mapping );
            if (!wine_server_call( req )) pe_mapping->image.map_addr = reply->addr;
        }
        SERVER_END_REQ;
    }

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    status = map_image_view( &view, &pe_mapping->image, size, limit_low, limit_high, alloc_type );
    if (status) goto done;

    status = map_image_into_view( view, &pe_mapping->nt_name, unix_fd, &pe_mapping->image,
                                  machine, shared_fd, needs_close );
    if (status == STATUS_SUCCESS)
    {
        if (offset)
        {
            free_pages( view, view->base, offset );
            size -= offset;
        }

        pe_mapping->image.base = wine_server_client_ptr( view->base );
        SERVER_START_REQ( map_image_view )
        {
            req->mapping = wine_server_obj_handle( mapping );
            req->base    = pe_mapping->image.base;
            req->size    = size;
            req->entry   = pe_mapping->image.entry_point;
            req->machine = pe_mapping->image.machine;
            req->offset  = offset;
            status = wine_server_call( req );
        }
        SERVER_END_REQ;
    }
    if (NT_SUCCESS(status))
    {
        if (is_builtin && !offset) add_builtin_module( view->base, NULL );
        *addr_ptr = view->base;
        *size_ptr = size;
        VIRTUAL_DEBUG_DUMP_VIEW( view );
    }
    else delete_view( view );

done:
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    if (needs_close) close( unix_fd );
    if (shared_needs_close) close( shared_fd );
    return status;
}


/***********************************************************************
 *             virtual_map_section
 *
 * Map a file section into memory.
 */
static unsigned int virtual_map_section( HANDLE handle, PVOID *addr_ptr, ULONG_PTR limit_low,
                                         ULONG_PTR limit_high, SIZE_T commit_size,
                                         const LARGE_INTEGER *offset_ptr, SIZE_T *size_ptr,
                                         ULONG alloc_type, ULONG protect, USHORT machine )
{
    unsigned int res;
    mem_size_t full_size;
    ACCESS_MASK access;
    SIZE_T size;
    struct pe_mapping_info *pe_mapping;
    void *base;
    int unix_handle = -1, needs_close;
    unsigned int vprot, sec_flags;
    struct file_view *view;
    LARGE_INTEGER offset;
    sigset_t sigset;

    switch(protect)
    {
    case PAGE_NOACCESS:
    case PAGE_READONLY:
    case PAGE_WRITECOPY:
        access = SECTION_MAP_READ;
        break;
    case PAGE_READWRITE:
        access = SECTION_MAP_WRITE;
        break;
    case PAGE_EXECUTE:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_WRITECOPY:
        access = SECTION_MAP_READ | SECTION_MAP_EXECUTE;
        break;
    case PAGE_EXECUTE_READWRITE:
        access = SECTION_MAP_WRITE | SECTION_MAP_EXECUTE;
        break;
    default:
        return STATUS_INVALID_PAGE_PROTECTION;
    }

    res = get_mapping_info( handle, access, &sec_flags, &full_size, &pe_mapping );
    if (res) return res;

    offset.QuadPart = offset_ptr ? offset_ptr->QuadPart : 0;

    if (pe_mapping)
    {
        SECTION_IMAGE_INFORMATION info;
        ULONG64 prev = 0;
        struct thread_data *data = get_thread_data();
        TEB64 *teb64 = get_teb64( data->teb );

        if (teb64)
        {
            prev = teb64->Tib.ArbitraryUserPointer;
            teb64->Tib.ArbitraryUserPointer = PtrToUlong(data->teb->Tib.ArbitraryUserPointer);
        }
        /* check if we can replace that mapping with the builtin */
        res = load_builtin( pe_mapping, machine, &info, addr_ptr, size_ptr,
                            limit_low, limit_high, offset.QuadPart );
        if (res == STATUS_IMAGE_ALREADY_LOADED)
            res = virtual_map_image( handle, addr_ptr, size_ptr, limit_low, limit_high,
                                     alloc_type, pe_mapping, machine, FALSE, offset.QuadPart );
        free_pe_mapping_info( pe_mapping );
        if (teb64) teb64->Tib.ArbitraryUserPointer = prev;
        return res;
    }

    base = *addr_ptr;
    if (offset.QuadPart >= full_size) return STATUS_INVALID_PARAMETER;
    if (*size_ptr)
    {
        size = *size_ptr;
        if (size > full_size - offset.QuadPart) return STATUS_INVALID_VIEW_SIZE;
    }
    else
    {
        size = full_size - offset.QuadPart;
        if (size != full_size - offset.QuadPart)  /* truncated */
        {
            WARN( "Files larger than 4Gb (%s) not supported on this platform\n",
                  wine_dbgstr_longlong(full_size) );
            return STATUS_INVALID_PARAMETER;
        }
    }
    if (!(size = ROUND_SIZE( 0, size, page_mask ))) return STATUS_INVALID_PARAMETER;  /* wrap-around */

    get_vprot_flags( protect, &vprot, FALSE );
    vprot |= sec_flags;
    if (!(sec_flags & SEC_RESERVE)) vprot |= VPROT_COMMITTED;

    if ((res = server_get_unix_fd( handle, 0, &unix_handle, &needs_close, NULL, NULL ))) return res;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    res = map_view( &view, base, size, alloc_type, vprot, limit_low, limit_high, 0 );
    if (res) goto done;

    TRACE( "handle=%p size=%lx offset=%s\n", handle, size, wine_dbgstr_longlong(offset.QuadPart) );
    res = map_file_into_view( view, unix_handle, 0, size, offset.QuadPart, vprot, needs_close );
    if (res == STATUS_SUCCESS)
    {
        /* file mappings must always be accessible */
        mprotect_range( view->base, view->size, vprot | VPROT_COMMITTED, 0 );

        SERVER_START_REQ( map_view )
        {
            req->mapping = wine_server_obj_handle( handle );
            req->access  = access;
            req->base    = wine_server_client_ptr( view->base );
            req->size    = size;
            req->start   = offset.QuadPart;
            res = wine_server_call( req );
        }
        SERVER_END_REQ;
    }
    else ERR( "mapping %p %lx %s failed\n", view->base, size, wine_dbgstr_longlong(offset.QuadPart) );

    if (NT_SUCCESS(res))
    {
        *addr_ptr = view->base;
        *size_ptr = size;
        VIRTUAL_DEBUG_DUMP_VIEW( view );
    }
    else delete_view( view );

done:
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    if (needs_close) close( unix_handle );
    return res;
}


/***********************************************************************
 *           virtual_init
 */
void virtual_init(void)
{
    void * const low_64k = (void *)0x10000;
    const struct preload_info **preload_info_ptr = dlsym( RTLD_DEFAULT, "wine_main_preload_info" );
    const struct preload_info *preload_info = preload_info_ptr ? *preload_info_ptr : NULL;
    pthread_mutexattr_t attr;

    pthread_key_create( &thread_data_key, NULL );
    pthread_mutexattr_init( &attr );
    pthread_mutexattr_settype( &attr, PTHREAD_MUTEX_RECURSIVE );
    pthread_mutex_init( &virtual_mutex, &attr );
    pthread_mutexattr_destroy( &attr );

#ifdef __aarch64__
    host_page_size = sysconf( _SC_PAGESIZE );
    host_page_mask = host_page_size - 1;
    TRACE( "host page size: %uk\n", (UINT)host_page_size / 1024 );
#endif
    host_addr_space_limit = get_host_addr_space_limit();
    TRACE( "host addr space limit: %p\n", host_addr_space_limit );

    mem_areas = anon_mmap_alloc( mem_areas_size * sizeof(*mem_areas), PROT_READ | PROT_WRITE );
    memcpy( mem_areas, initial_mem_areas, mem_areas_count * sizeof(*mem_areas) );

    if (preload_info) for (int i = 0; preload_info[i].size; i++)
    {
        void *addr = preload_info[i].addr;
        size_t size = preload_info[i].size;

        dos_space_start = min( dos_space_start, addr );
        if (addr < low_64k)
        {
            size -= (char *)low_64k - (char *)addr;
            addr = low_64k;
        }
        set_mem_area_state( addr, size, AREA_RESERVED );

        if (addr < high_range.start) low_range.end = max( (char *)low_range.end, (char *)addr + size );
    }
    else
    {
        reserve_area( low_range.start, low_range.end );
        if (!is_win64) reserve_area( high_range.start, high_range.end );
    }

    if (high_range.start > host_addr_space_limit)
        high_range.start = high_range.end = ROUND_ADDR( host_addr_space_limit, limit_4g - 1 );

#ifdef _WIN64
    pages_vprot_size = ((size_t)host_addr_space_limit >> page_shift >> pages_vprot_shift) + 1;
    pages_vprot = calloc( pages_vprot_size, sizeof(*pages_vprot) );
    assert( pages_vprot != NULL );
#else
    pages_vprot = anon_mmap_alloc( 1U << (32 - page_shift), PROT_READ | PROT_WRITE );
    assert( pages_vprot != MAP_FAILED );
#endif
    view_block_start = anon_mmap_alloc( view_block_size, PROT_READ | PROT_WRITE );
    view_block_end = view_block_start + view_block_size / sizeof(*view_block_start);
    assert( view_block_start != MAP_FAILED );

    write_exec_disallowed = is_write_exec_disallowed( view_block_start );
    wine_rb_init( &views_tree, compare_view );
    kernel_writewatch_init();
}


/***********************************************************************
 *           get_host_page_size
 */
UINT_PTR get_host_page_size(void)
{
    return host_page_size;
}


/***********************************************************************
 *           virtual_get_system_info
 */
void virtual_get_system_info( SYSTEM_BASIC_INFORMATION *info, BOOL wow64 )
{
#if defined(HAVE_SYSINFO) \
    && defined(HAVE_STRUCT_SYSINFO_TOTALRAM) && defined(HAVE_STRUCT_SYSINFO_MEM_UNIT)
    struct sysinfo sinfo;

    if (!sysinfo(&sinfo))
    {
        ULONG64 total = (ULONG64)sinfo.totalram * sinfo.mem_unit;
        info->MmHighestPhysicalPage = max(1, total / page_size);
    }
#elif defined(_SC_PHYS_PAGES)
    LONG64 phys_pages = sysconf( _SC_PHYS_PAGES );

    info->MmHighestPhysicalPage = max(1, phys_pages);
#else
    info->MmHighestPhysicalPage = 0x7fffffff / page_size;
#endif

    info->unknown                 = 0;
    info->KeMaximumIncrement      = 0;  /* FIXME */
    info->PageSize                = page_size;
    info->MmLowestPhysicalPage    = 1;
    info->MmNumberOfPhysicalPages = info->MmHighestPhysicalPage - info->MmLowestPhysicalPage;
    info->AllocationGranularity   = granularity_mask + 1;
    info->LowestUserAddress       = (void *)0x10000;
    info->ActiveProcessorsAffinityMask = get_system_affinity_mask();
    info->NumberOfProcessors      = cpu_count;
    if (wow64) info->HighestUserAddress = (char *)get_wow_user_space_limit() - 1;
    else info->HighestUserAddress = (char *)user_space_limit - 1;
}


/***********************************************************************
 *           virtual_map_builtin_module
 */
NTSTATUS virtual_map_builtin_module( HANDLE mapping, void **module, SIZE_T *size,
                                     SECTION_IMAGE_INFORMATION *info, ULONG_PTR limit_low,
                                     ULONG_PTR limit_high, WORD machine, BOOL prefer_native, off_t offset )
{
    mem_size_t full_size;
    unsigned int sec_flags;
    struct pe_mapping_info *pe_mapping;
    NTSTATUS status;

    if ((status = get_mapping_info( mapping, SECTION_MAP_READ, &sec_flags, &full_size, &pe_mapping )))
        return status;

    if (!pe_mapping) return STATUS_INVALID_PARAMETER;

    *module = NULL;
    *size = 0;

    if (!pe_mapping->image.wine_builtin) /* ignore non-builtins */
    {
        if (!pe_mapping->image.wine_fakedll)
            WARN_(module)( "%s found in WINEDLLPATH but not a builtin, ignoring\n",
                           debugstr_us(&pe_mapping->nt_name) );
        status = STATUS_DLL_NOT_FOUND;
    }
    else if (prefer_native && (pe_mapping->image.dll_charact & IMAGE_DLLCHARACTERISTICS_PREFER_NATIVE))
    {
        TRACE_(module)( "%s has prefer-native flag, ignoring builtin\n",
                        debugstr_us(&pe_mapping->nt_name) );
        status = STATUS_IMAGE_ALREADY_LOADED;
    }
    else
    {
        status = virtual_map_image( mapping, module, size, limit_low, limit_high, 0,
                                    pe_mapping, machine, TRUE, offset );
        virtual_fill_image_information( &pe_mapping->image, info );
    }

    free_pe_mapping_info( pe_mapping );
    return status;
}


/***********************************************************************
 *           virtual_map_main_module
 */
NTSTATUS virtual_map_main_module( HANDLE mapping, USHORT machine )
{
    unsigned int status;
    mem_size_t full_size;
    unsigned int sec_flags;
    struct pe_mapping_info *pe_mapping;
    SIZE_T size = 0;
    ULONG_PTR limit_high = 0;

    if ((status = get_mapping_info( mapping, SECTION_MAP_READ, &sec_flags, &full_size, &pe_mapping )))
        return status;

    if (!pe_mapping) return STATUS_INVALID_PARAMETER;

    if (!is_machine_64bit( pe_mapping->image.machine )) limit_high = (limit_2g - 1) & ~granularity_mask;
    main_module = NULL;

    /* check if we can replace that mapping with the builtin */
    status = load_builtin( pe_mapping, machine, &main_image_info, &main_module, &size, 0, limit_high, 0 );
    if (status == STATUS_IMAGE_ALREADY_LOADED)
    {
        status = virtual_map_image( mapping, &main_module, &size, 0, limit_high, 0,
                                    pe_mapping, machine, FALSE, 0 );
        virtual_fill_image_information( &pe_mapping->image, &main_image_info );
    }
    free_pe_mapping_info( pe_mapping );
    return status;
}


/***********************************************************************
 *           virtual_create_builtin_view
 */
NTSTATUS virtual_create_builtin_view( void *module, const UNICODE_STRING *nt_name,
                                      struct pe_image_info *info, void *so_handle )
{
    NTSTATUS status;
    sigset_t sigset;
    IMAGE_DOS_HEADER *dos = module;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)((char *)dos + dos->e_lfanew);
    SIZE_T size = info->map_size;
    IMAGE_SECTION_HEADER *sec;
    struct file_view *view;
    void *base = wine_server_get_ptr( info->base );
    int i;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    status = create_view( &view, base, size, SEC_IMAGE | SEC_FILE | VPROT_SYSTEM |
                          VPROT_COMMITTED | VPROT_READ | VPROT_WRITECOPY | VPROT_EXEC );
    if (!status)
    {
        TRACE( "created %p-%p for %s\n", base, (char *)base + size, debugstr_us(nt_name) );

        /* The PE header is always read-only, no write, no execute. */
        set_page_vprot( base, page_size, VPROT_COMMITTED | VPROT_READ );

        sec = IMAGE_FIRST_SECTION( nt );
        for (i = 0; i < nt->FileHeader.NumberOfSections; i++)
        {
            BYTE flags = VPROT_COMMITTED;

            if (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) flags |= VPROT_EXEC;
            if (sec[i].Characteristics & IMAGE_SCN_MEM_READ) flags |= VPROT_READ;
            if (sec[i].Characteristics & IMAGE_SCN_MEM_WRITE) flags |= VPROT_WRITE;
            set_page_vprot( (char *)base + sec[i].VirtualAddress, sec[i].Misc.VirtualSize, flags );
        }

        SERVER_START_REQ( map_builtin_view )
        {
            wine_server_add_data( req, info, sizeof(*info) );
            wine_server_add_data( req, nt_name->Buffer, nt_name->Length );
            status = wine_server_call( req );
        }
        SERVER_END_REQ;

        if (!status)
        {
            add_builtin_module( view->base, so_handle );
            VIRTUAL_DEBUG_DUMP_VIEW( view );
            if (is_beyond_limit( base, size, working_set_limit )) working_set_limit = address_space_limit;
        }
        else delete_view( view );
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );

    return status;
}


/***********************************************************************
 *           virtual_relocate_module
 */
NTSTATUS virtual_relocate_module( void *module )
{
    char *ptr = module;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(ptr + ((IMAGE_DOS_HEADER *)module)->e_lfanew);
    IMAGE_DATA_DIRECTORY *relocs;
    IMAGE_BASE_RELOCATION *rel, *end;
    IMAGE_SECTION_HEADER *sec;
    ULONG total_size = ROUND_SIZE( 0, nt->OptionalHeader.SizeOfImage, page_mask );
    ULONG *protect_old, i;
    ULONG_PTR image_base;
    INT_PTR delta;

    if (nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        image_base = ((const IMAGE_NT_HEADERS64 *)nt)->OptionalHeader.ImageBase;
    else
        image_base = ((const IMAGE_NT_HEADERS32 *)nt)->OptionalHeader.ImageBase;


    if (!(delta = (ULONG_PTR)module - image_base)) return STATUS_SUCCESS;

    if (nt->FileHeader.Characteristics & IMAGE_FILE_RELOCS_STRIPPED)
    {
        ERR( "Need to relocate module from %p to %p, but relocation records are stripped\n",
             (void *)image_base, module );
        return STATUS_CONFLICTING_ADDRESSES;
    }

    TRACE( "%p -> %p\n", (void *)image_base, module );

    if (!(relocs = get_data_dir( nt, total_size, IMAGE_DIRECTORY_ENTRY_BASERELOC ))) return STATUS_SUCCESS;

    if (!(protect_old = malloc( nt->FileHeader.NumberOfSections * sizeof(*protect_old ))))
        return STATUS_NO_MEMORY;

    sec = IMAGE_FIRST_SECTION( nt );
    for (i = 0; i < nt->FileHeader.NumberOfSections; i++)
    {
        void *addr = (char *)module + sec[i].VirtualAddress;
        SIZE_T size = sec[i].SizeOfRawData;
        NtProtectVirtualMemory( NtCurrentProcess(), &addr, &size, PAGE_READWRITE, &protect_old[i] );
    }


    rel = (IMAGE_BASE_RELOCATION *)((char *)module + relocs->VirtualAddress);
    end = (IMAGE_BASE_RELOCATION *)((char *)rel + relocs->Size);

    while (rel && rel < end - 1 && rel->SizeOfBlock && rel->VirtualAddress < total_size)
        rel = process_relocation_block( (char *)module + rel->VirtualAddress, rel, delta );

    for (i = 0; i < nt->FileHeader.NumberOfSections; i++)
    {
        void *addr = (char *)module + sec[i].VirtualAddress;
        SIZE_T size = sec[i].SizeOfRawData;
        NtProtectVirtualMemory( NtCurrentProcess(), &addr, &size, protect_old[i], &protect_old[i] );
    }
    free( protect_old );
    return STATUS_SUCCESS;
}


/* set some initial values in a new TEB */
static void init_teb( struct thread_data *data, void *ptr )
{
    TEB *teb = ptr;

#ifdef _WIN64
    if (wow_peb)
    {
        TEB32 *teb32 = (TEB32 *)((char *)ptr + teb_offset);

        teb32->Peb = PtrToUlong( wow_peb );
        teb32->Tib.Self = PtrToUlong( teb32 );
        teb32->Tib.ExceptionList = ~0u;
        teb32->Tib.FiberData = 0x1e00;
        teb32->ClientId.UniqueProcess = pid;
        teb32->ClientId.UniqueThread  = data->tid;
        teb32->ActivationContextStackPointer = PtrToUlong( &teb32->ActivationContextStack );
        teb32->ActivationContextStack.FrameListCache.Flink =
            teb32->ActivationContextStack.FrameListCache.Blink =
                PtrToUlong( &teb32->ActivationContextStack.FrameListCache );
        teb32->StaticUnicodeString.Buffer = PtrToUlong( teb32->StaticUnicodeBuffer );
        teb32->StaticUnicodeString.MaximumLength = sizeof( teb32->StaticUnicodeBuffer );
        teb32->RealClientId  = teb32->ClientId;
        teb32->GdiBatchCount = PtrToUlong( teb );
        teb32->WowTebOffset  = -teb_offset;
        teb->Tib.ExceptionList = (void *)teb32;
        teb->WowTebOffset = teb_offset;
    }
#else
    if (wow_peb)
    {
        TEB64 *teb64 = ptr;

        teb = (TEB *)((char *)ptr + teb_offset);
        teb64->Peb = PtrToUlong( wow_peb );
        teb64->Tib.Self = PtrToUlong( teb64 );
        teb64->Tib.ExceptionList = PtrToUlong( teb );
        teb64->Tib.FiberData = 0x1e00;
        teb64->ClientId.UniqueProcess = pid;
        teb64->ClientId.UniqueThread  = data->tid;
        teb64->ActivationContextStackPointer = PtrToUlong( &teb64->ActivationContextStack );
        teb64->ActivationContextStack.FrameListCache.Flink =
            teb64->ActivationContextStack.FrameListCache.Blink =
                PtrToUlong( &teb64->ActivationContextStack.FrameListCache );
        teb64->StaticUnicodeString.Buffer = PtrToUlong( teb64->StaticUnicodeBuffer );
        teb64->StaticUnicodeString.MaximumLength = sizeof( teb64->StaticUnicodeBuffer );
        teb64->TlsSlots[WOW64_TLS_FILESYSREDIR] = data->filesys_redir;
        teb64->RealClientId = teb64->ClientId;
        teb64->WowTebOffset = teb_offset;
        teb->GdiBatchCount = PtrToUlong( teb64 );
        teb->WowTebOffset  = -teb_offset;
    }
    teb->Tib.ExceptionList = (void *)~0u;
#endif
    teb->Peb = peb;
    teb->Tib.Self = &teb->Tib;
    teb->Tib.StackBase = (void *)~0ul;
    teb->Tib.FiberData = (void *)0x1e00;
    teb->ClientId = make_client_id( pid, data->tid );
    teb->ActivationContextStackPointer = &teb->ActivationContextStack;
    InitializeListHead( &teb->ActivationContextStack.FrameListCache );
    teb->StaticUnicodeString.Buffer = teb->StaticUnicodeBuffer;
    teb->StaticUnicodeString.MaximumLength = sizeof(teb->StaticUnicodeBuffer);
    teb->RealClientId = teb->ClientId;
    data->teb = teb;
    list_add_head( &teb_list, &data->entry );
}

static struct thread_data *init_thread_data( void *ptr )
{
    struct thread_data *data = ptr;
    data->request_fd = -1;
    data->reply_fd   = -1;
    data->wait_fd[0] = -1;
    data->wait_fd[1] = -1;
    data->alert_fd   = -1;
#ifdef VALGRIND_STACK_REGISTER
    VALGRIND_STACK_REGISTER( (char *)data + signal_stack_mask + 1, (char *)data + kernel_stack_size );
#endif
    return data;
}

/* enable use of a large address space when allowed by the application */
static void set_large_address_space(void)
{
    if (is_machine_64bit( main_image_info.Machine )) return;

    if (main_image_info.Machine == IMAGE_FILE_MACHINE_I386)
    {
        /* reserve the DOS area, and make it accessible (except the low 64K)
         * to hide bugs in broken apps like Excel 2003 */
        char *end, *start = address_space_start;  /* low 64K */
        address_space_start = (void *)0x110000;
        end = min( address_space_start, main_module );
        if (end > start) map_fixed_area( start, end - start, PROT_READ | PROT_WRITE );
    }

    if (is_win64)
    {
        if (main_image_info.ImageCharacteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE)
        {
            user_space_wow_limit = limit_4g - 1;
            /* block a bit of top memory: some apps break if the entire high 2G is available */
            set_mem_area_state( (void *)0xfffe0000, 0x20000, AREA_BLOCKED );
        }
        else
        {
            user_space_wow_limit = limit_2g - 1;
            set_mem_area_state( (void *)0x7fff0000, 0x10000, AREA_BLOCKED );
        }
    }
    else if (!(main_image_info.ImageCharacteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE))
    {
        reserve_area( (void *)limit_2g, host_addr_space_limit );
        return;
    }
    user_space_limit = working_set_limit = address_space_limit;
}

/* initialize DEP flags */
static void set_data_execution_prevention(void)
{
    ULONG flags = MEM_EXECUTE_OPTION_DISABLE | MEM_EXECUTE_OPTION_PERMANENT;

    if (is_machine_64bit( main_image_info.Machine )) return;  /* DEP is always enabled on 64-bit */

    if (!(mitigation_options[0] & PROCESS_CREATION_MITIGATION_POLICY_DEP_ENABLE)) return;
    if (!(mitigation_options[0] & PROCESS_CREATION_MITIGATION_POLICY_DEP_ATL_THUNK_ENABLE))
        flags |= MEM_EXECUTE_OPTION_DISABLE_THUNK_EMULATION;

    NtSetInformationProcess( GetCurrentProcess(), ProcessExecuteFlags, &flags, sizeof(flags) );
}

/* randomize address space layout after the main exe is loaded */
static void randomize_address_space(void)
{
    UINT random[2];
    UINT_PTR offset;

    switch (mitigation_options[0] & PROCESS_CREATION_MITIGATION_POLICY_BOTTOM_UP_ASLR_MASK)
    {
    case PROCESS_CREATION_MITIGATION_POLICY_BOTTOM_UP_ASLR_ALWAYS_OFF:
        return;
    case PROCESS_CREATION_MITIGATION_POLICY_BOTTOM_UP_ASLR_ALWAYS_ON:
        break;
    default:
        if (main_image_info.ImageCharacteristics & IMAGE_FILE_RELOCS_STRIPPED) return;
        if (!(main_image_info.DllCharacteristics & IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE)) return;
        break;
    }

    get_random( random, sizeof(random) );

    /* randomize low range */

    offset = random[0] >> 8;
    switch (mitigation_options[0] & PROCESS_CREATION_MITIGATION_POLICY_HIGH_ENTROPY_ASLR_MASK)
    {
    default:
        if (!(main_image_info.DllCharacteristics & IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA)) break;
        /* fall through */
    case PROCESS_CREATION_MITIGATION_POLICY_HIGH_ENTROPY_ASLR_ALWAYS_ON:
        if (is_machine_64bit( main_image_info.Machine )) offset = limit_4g + ((ULONG_PTR)random[0] << 8);
        break;
    case PROCESS_CREATION_MITIGATION_POLICY_HIGH_ENTROPY_ASLR_ALWAYS_OFF:
        break;
    }
    offset &= (ULONG_PTR)host_addr_space_limit >> 2;
    low_range.start = (char *)address_space_start + (offset & ~granularity_mask);
    low_range.end = max( low_range.start, low_range.end );

    /* randomize high range */

    if (is_win64)
    {
        offset = random[1];
        top_down_wow_offset = (random[1] >> 8) & ~granularity_mask;
    }
    else offset = random[1] >> 8;

    high_range.end = (char *)high_range.end - (offset & ~granularity_mask);
    high_range.start = min( high_range.start, high_range.end );
    TRACE( "low %p high %p\n", low_range.start, high_range.end );
}


/***********************************************************************
 *           virtual_alloc_first_thread_data
 */
struct thread_data *virtual_alloc_first_thread_data(void)
{
    unsigned int status;
    struct thread_data *thread_data;
    struct file_view *view;
    size_t size = signal_stack_mask + 1 + kernel_stack_size;
    void *ptr;

    /* reserve space for shared user data */
    status = map_view( &view, user_shared_data, page_size, 0, VPROT_READ | VPROT_COMMITTED, 0, 0, 0 );
    if (status)
    {
        ERR( "wine: failed to map the shared user data: %08x\n", status );
        exit(1);
    }

    ptr = map_anon_area( size, PROT_READ | PROT_WRITE, granularity_mask );
    assert( ptr != MAP_FAILED );
    status = create_view( &view, ptr, size, VPROT_READ | VPROT_WRITE | VPROT_COMMITTED );
    assert( !status );
    VIRTUAL_DEBUG_DUMP_VIEW( view );

    thread_data = init_thread_data( view->base );
    pthread_setspecific( thread_data_key, thread_data );
    return thread_data;
}


/***********************************************************************
 *           virtual_alloc_first_teb
 */
void virtual_alloc_first_teb(void)
{
    void *ptr;
    unsigned int status;
    struct file_view *view;
    struct thread_data *data = get_thread_data();

    set_large_address_space();
    set_data_execution_prevention();
    randomize_address_space();

    teb_block_size = ROUND_SIZE( 0, sizeof(TEB), page_mask );
    if (is_wow64()) teb_block_size += ROUND_SIZE( 0, sizeof(WOW_TEB), page_mask );
    teb_block_size += page_size;  /* for debug info */

    status = map_view( &view, NULL, 16 * teb_block_size, 0, VPROT_READ | VPROT_WRITE,
                       0, user_space_wow_limit & ~granularity_mask, 0 );
    assert( !status );
    teb_block = view->base;
    teb_block_pos = 14;
    ptr = (char *)teb_block + 14 * teb_block_size;
    peb = (PEB *)((char *)ptr + teb_block_size);
    if (is_wow64())
    {
#ifdef _WIN64
        wow_peb = (PEB32 *)((char *)peb + page_size);
#else
        wow_peb = (PEB64 *)peb;
        peb = (PEB *)((char *)peb + page_size);
#endif
    }
    set_protection( view, ptr, 2 * teb_block_size, PAGE_READWRITE );

    if (arm64ec_view) peb->EcCodeBitMap = arm64ec_view->base;
    init_teb( data, ptr );
    VIRTUAL_DEBUG_DUMP_VIEW( view );
}


/***********************************************************************
 *           virtual_alloc_teb
 */
NTSTATUS virtual_alloc_teb( struct thread_data *data )
{
    sigset_t sigset;
    void *ptr;
    SIZE_T size;
    NTSTATUS status = STATUS_SUCCESS;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (next_free_teb)
    {
        ptr = next_free_teb;
        next_free_teb = *(void **)ptr;
        memset( ptr, 0, teb_block_size );
    }
    else
    {
        if (!teb_block_pos)
        {
            struct file_view *view;

            if ((status = map_view( &view, NULL, 32 * teb_block_size, 0, VPROT_READ | VPROT_WRITE,
                                    0, user_space_wow_limit & ~granularity_mask, 0 )))
            {
                server_leave_uninterrupted_section( &virtual_mutex, &sigset );
                return status;
            }
            teb_block = view->base;
            teb_block_pos = 32;
        }
        ptr = ((char *)teb_block + --teb_block_pos * teb_block_size);
        size = teb_block_size;
        NtAllocateVirtualMemory( NtCurrentProcess(), (void **)&ptr, 0, &size,
                                 MEM_COMMIT, PAGE_READWRITE );
    }
    init_teb( data, ptr );

    if ((status = signal_alloc_thread( data->teb )))
    {
        *(void **)ptr = next_free_teb;
        next_free_teb = ptr;
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}


/***********************************************************************
 *           virtual_alloc_thread_data
 */
struct thread_data *virtual_alloc_thread_data(void)
{
    NTSTATUS status;
    sigset_t sigset;
    struct file_view *view;
    struct thread_data *data = NULL;
    SIZE_T size = signal_stack_mask + 1 + kernel_stack_size;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    status = map_view( &view, NULL, size, 0, VPROT_READ | VPROT_WRITE | VPROT_COMMITTED, limit_4g, 0, 0 );
    if (!status)
    {
        data = init_thread_data( view->base );
        VIRTUAL_DEBUG_DUMP_VIEW( view );
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return data;
}


/***********************************************************************
 *           virtual_free_thread_data
 */
void virtual_free_thread_data( struct thread_data *data )
{
    TEB *teb;
    void *ptr;
    SIZE_T size;
    sigset_t sigset;
    WOW_TEB *wow_teb;

    if (process_exiting) return;

    if (!(teb = data->teb)) goto done;

    if (teb->DeallocationStack)
    {
        size = 0;
        NtFreeVirtualMemory( GetCurrentProcess(), &teb->DeallocationStack, &size, MEM_RELEASE );
    }
#ifdef __aarch64__
    if (teb->ChpeV2CpuAreaInfo)
    {
        size = 0;
        NtFreeVirtualMemory( GetCurrentProcess(), (void **)&teb->ChpeV2CpuAreaInfo, &size, MEM_RELEASE );
    }
#endif
    if ((wow_teb = get_wow_teb( teb )) && (ptr = ULongToPtr( wow_teb->DeallocationStack )))
    {
        size = 0;
        NtFreeVirtualMemory( GetCurrentProcess(), &ptr, &size, MEM_RELEASE );
    }

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    signal_free_thread( teb );
    list_remove( &data->entry );
    ptr = teb;
    if (is_old_wow64()) ptr = (char *)ptr - teb_offset;
    *(void **)ptr = next_free_teb;
    next_free_teb = ptr;
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );

 done:
    size = 0;
    ptr = data;
    NtFreeVirtualMemory( GetCurrentProcess(), &ptr, &size, MEM_RELEASE );
}


/* LDT support */

#if defined(__i386__) || defined(__x86_64__)

static struct ldt_bits *ldt_copy;

UINT ldt_bitmap[LDT_SIZE / 32] = { ~0u };

/***********************************************************************
 *           ldt_update_entry
 */
WORD ldt_update_entry( WORD sel, LDT_ENTRY entry )
{
    unsigned int index = sel >> 3;

    if (!ldt_copy)
    {
        struct file_view *view;

        if (map_view( &view, NULL, sizeof(ldt_copy[0]) * LDT_SIZE, MEM_TOP_DOWN,
                      VPROT_COMMITTED | VPROT_READ | VPROT_WRITE,
                      is_win64 ? limit_2g : 0, limit_4g, 0 )) return 0;
        ldt_copy = view->base;
        if (is_win64) wow_peb->SpareUlongs[0] = PtrToUlong( ldt_copy );
        else peb->SpareUlongs[0] = PtrToUlong( ldt_copy );
    }

    ldt_set_entry( sel, entry );
    ldt_copy[index].base        = ldt_get_base( entry );
    ldt_copy[index].limit       = entry.LimitLow | (entry.HighWord.Bits.LimitHi << 16);
    ldt_copy[index].type        = entry.HighWord.Bits.Type;
    ldt_copy[index].granularity = entry.HighWord.Bits.Granularity;
    ldt_copy[index].default_big = entry.HighWord.Bits.Default_Big;
    ldt_bitmap[index / 32] |= 1u << (index & 31);
    return sel;
}

/***********************************************************************
 *           ldt_get_entry
 */
NTSTATUS ldt_get_entry( WORD sel, CLIENT_ID client_id, LDT_ENTRY *entry )
{
    NTSTATUS status = STATUS_SUCCESS;
    struct ldt_bits bits = { 0 };
    unsigned int idx = sel >> 3;

    if (HandleToULong(client_id.UniqueProcess) == pid)
    {
        if (ldt_copy) bits = ldt_copy[idx];
    }
    else
    {
        HANDLE process;
        ULONG ptr = 0;
        PEB32 *peb32 = NULL;

        if ((status = NtOpenProcess( &process, PROCESS_ALL_ACCESS, NULL, &client_id ))) return status;

        if (!is_win64)
        {
            PROCESS_BASIC_INFORMATION pbi;

            NtQueryInformationProcess( process, ProcessBasicInformation, &pbi, sizeof(pbi), NULL );
            peb32 = (PEB32 *)pbi.PebBaseAddress;
        }
        else NtQueryInformationProcess( process, ProcessWow64Information, &peb32, sizeof(peb32), NULL );

        if (!NtReadVirtualMemory( process, &peb32->SpareUlongs[0], &ptr, sizeof(ptr), NULL ) && ptr)
        {
            struct ldt_bits *ldt = ULongToPtr( ptr );
            NtReadVirtualMemory( process, &ldt[idx], &bits, sizeof(bits), NULL );
        }
        NtClose( process );
    }

    if (bits.base || bits.limit || bits.type) *entry = ldt_make_entry( bits );
    else status = STATUS_UNSUCCESSFUL;

    return status;
}

/******************************************************************************
 *           NtSetLdtEntries   (NTDLL.@)
 *           ZwSetLdtEntries   (NTDLL.@)
 */
NTSTATUS WINAPI NtSetLdtEntries( ULONG sel1, ULONG entry1_low, ULONG entry1_high, ULONG sel2, ULONG entry2_low, ULONG entry2_high )
{
    sigset_t sigset;
    union { LDT_ENTRY entry; ULONG ul[2]; } entry;

    if (is_win64 && !is_wow64()) return STATUS_NOT_IMPLEMENTED;
    if (sel1 >> 16 || sel2 >> 16) return STATUS_INVALID_LDT_DESCRIPTOR;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (sel1)
    {
        entry.ul[0] = entry1_low;
        entry.ul[1] = entry1_high;
        ldt_update_entry( sel1, entry.entry );
    }
    if (sel2)
    {
        entry.ul[0] = entry2_low;
        entry.ul[1] = entry2_high;
        ldt_update_entry( sel2, entry.entry );
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return STATUS_SUCCESS;
}

#else /* defined(__i386__) || defined(__x86_64__) */

/******************************************************************************
 *           NtSetLdtEntries   (NTDLL.@)
 *           ZwSetLdtEntries   (NTDLL.@)
 */
NTSTATUS WINAPI NtSetLdtEntries( ULONG sel1, ULONG entry1_low, ULONG entry1_high, ULONG sel2, ULONG entry2_low, ULONG entry2_high )
{
    return STATUS_NOT_IMPLEMENTED;
}

#endif /* defined(__i386__) || defined(__x86_64__) */


/***********************************************************************
 *           virtual_clear_tls_index
 */
NTSTATUS virtual_clear_tls_index( ULONG index )
{
    struct thread_data *data;
    sigset_t sigset;

    if (index < TLS_MINIMUM_AVAILABLE)
    {
        server_enter_uninterrupted_section( &virtual_mutex, &sigset );
        LIST_FOR_EACH_ENTRY( data, &teb_list, struct thread_data, entry )
        {
            TEB *teb = data->teb;
#ifdef _WIN64
            WOW_TEB *wow_teb = get_wow_teb( teb );
            if (wow_teb) wow_teb->TlsSlots[index] = 0;
            else
#endif
            teb->TlsSlots[index] = 0;
        }
        server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    }
    else
    {
        index -= TLS_MINIMUM_AVAILABLE;
        if (index >= 8 * sizeof(peb->TlsExpansionBitmapBits)) return STATUS_INVALID_PARAMETER;

        server_enter_uninterrupted_section( &virtual_mutex, &sigset );
        LIST_FOR_EACH_ENTRY( data, &teb_list, struct thread_data, entry )
        {
            TEB *teb = data->teb;
#ifdef _WIN64
            WOW_TEB *wow_teb = get_wow_teb( teb );
            if (wow_teb)
            {
                if (wow_teb->TlsExpansionSlots)
                    ((ULONG *)ULongToPtr( wow_teb->TlsExpansionSlots ))[index] = 0;
            }
            else
#endif
            if (teb->TlsExpansionSlots) teb->TlsExpansionSlots[index] = 0;
        }
        server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    }
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           virtual_alloc_thread_stack
 */
NTSTATUS virtual_alloc_thread_stack( INITIAL_TEB *stack, ULONG_PTR limit_low, ULONG_PTR limit_high,
                                     SIZE_T reserve_size, SIZE_T commit_size, BOOL guard_page )
{
    struct file_view *view;
    NTSTATUS status;
    sigset_t sigset;
    SIZE_T size;

    if (!reserve_size) reserve_size = main_image_info.MaximumStackSize;
    if (!commit_size) commit_size = main_image_info.CommittedStackSize;

    size = max( reserve_size, commit_size );
    if (size < 1024 * 1024) size = 1024 * 1024;  /* Xlib needs a large stack */
    size = ROUND_SIZE( 0, size, granularity_mask );

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    status = map_view( &view, NULL, size, 0, VPROT_READ | VPROT_WRITE | VPROT_COMMITTED,
                       limit_low, limit_high, 0 );
    if (status != STATUS_SUCCESS) goto done;

#ifdef VALGRIND_STACK_REGISTER
    VALGRIND_STACK_REGISTER( view->base, (char *)view->base + view->size );
#endif

    /* setup no access guard page */
    if (guard_page)
    {
        reset_page_vprot( view->base, host_page_size );
        set_page_vprot( (char *)view->base + host_page_size, host_page_size,
                        VPROT_READ | VPROT_WRITE | VPROT_COMMITTED | VPROT_GUARD );
        mprotect_range( view->base, 2 * host_page_size , 0, 0 );
    }
    VIRTUAL_DEBUG_DUMP_VIEW( view );

    /* note: limit is lower than base since the stack grows down */
    stack->OldStackBase = 0;
    stack->OldStackLimit = 0;
    stack->DeallocationStack = view->base;
    stack->StackBase = (char *)view->base + view->size;
    stack->StackLimit = (char *)view->base + (guard_page ? 2 * host_page_size : 0);
done:
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}


static const WCHAR shared_data_nameW[] = {'\\','K','e','r','n','e','l','O','b','j','e','c','t','s',
                                          '\\','_','_','w','i','n','e','_','u','s','e','r','_','s','h','a','r','e','d','_','d','a','t','a',0};

/***********************************************************************
 *           virtual_map_user_shared_data
 */
void virtual_map_user_shared_data(void)
{
    UNICODE_STRING name_str = RTL_CONSTANT_STRING( shared_data_nameW );
    OBJECT_ATTRIBUTES attr = { sizeof(attr), 0, &name_str };
    unsigned int status;
    HANDLE section;
    int res, fd, needs_close;

    if ((status = NtOpenSection( &section, SECTION_ALL_ACCESS, &attr )))
    {
        ERR( "failed to open the USD section: %08x\n", status );
        exit(1);
    }
    if ((res = server_get_unix_fd( section, 0, &fd, &needs_close, NULL, NULL )) ||
        (user_shared_data != mmap( user_shared_data, page_size, PROT_READ, MAP_SHARED|MAP_FIXED, fd, 0 )))
    {
        ERR( "failed to remap the process USD: %d\n", res );
        exit(1);
    }
    if (needs_close) close( fd );
    NtClose( section );
}


/******************************************************************
 *		virtual_init_user_shared_data
 *
 * Initialize user shared data before running wineboot.
 */
void virtual_init_user_shared_data(void)
{
    UNICODE_STRING name_str = RTL_CONSTANT_STRING( shared_data_nameW );
    OBJECT_ATTRIBUTES attr = { sizeof(attr), 0, &name_str };
    SYSTEM_BASIC_INFORMATION info;
    KUSER_SHARED_DATA *data;
    unsigned int status;
    HANDLE section;
    int res, fd, needs_close;

    if ((status = NtOpenSection( &section, SECTION_ALL_ACCESS, &attr )))
    {
        ERR( "failed to open the USD section: %08x\n", status );
        exit(1);
    }
    if ((res = server_get_unix_fd( section, 0, &fd, &needs_close, NULL, NULL )) ||
        (data = mmap( NULL, sizeof(*data), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0 )) == MAP_FAILED)
    {
        ERR( "failed to remap the process USD: %d\n", res );
        exit(1);
    }
    if (needs_close) close( fd );
    NtClose( section );

    virtual_get_system_info( &info, FALSE );

    data->TickCountMultiplier   = 1 << 24;
    data->LargePageMinimum      = 2 * 1024 * 1024;
    data->SystemCall            = 1;
    data->NumberOfPhysicalPages = info.MmNumberOfPhysicalPages;
    data->NXSupportPolicy       = NX_SUPPORT_POLICY_OPTIN;
    data->ActiveProcessorCount  = cpu_count;
    data->ActiveGroupCount      = 1;

    switch (native_machine)
    {
    case IMAGE_FILE_MACHINE_I386:  data->NativeProcessorArchitecture = PROCESSOR_ARCHITECTURE_INTEL; break;
    case IMAGE_FILE_MACHINE_AMD64: data->NativeProcessorArchitecture = PROCESSOR_ARCHITECTURE_AMD64; break;
    case IMAGE_FILE_MACHINE_ARMNT: data->NativeProcessorArchitecture = PROCESSOR_ARCHITECTURE_ARM; break;
    case IMAGE_FILE_MACHINE_ARM64: data->NativeProcessorArchitecture = PROCESSOR_ARCHITECTURE_ARM64; break;
    }

    init_shared_data_cpuinfo( data );
    munmap( data, sizeof(*data) );
}


struct thread_stack_info
{
    char  *start;
    char  *limit;
    char  *end;
    SIZE_T guaranteed;
    BOOL   is_wow;
};

/***********************************************************************
 *           is_inside_thread_stack
 */
static BOOL is_inside_thread_stack( struct thread_data *data, void *ptr, struct thread_stack_info *stack )
{
    TEB *teb;
    WOW_TEB *wow_teb;
    size_t min_guaranteed = max( page_size * (is_win64 ? 2 : 1), host_page_size );

    if (!(teb = data->teb)) return FALSE;
    stack->start = teb->DeallocationStack;
    stack->limit = teb->Tib.StackLimit;
    stack->end   = teb->Tib.StackBase;
    stack->guaranteed = max( teb->GuaranteedStackBytes, min_guaranteed );
    stack->is_wow = FALSE;
    if ((char *)ptr >= stack->start && (char *)ptr < stack->end) return TRUE;

    if (!(wow_teb = get_wow_teb( teb ))) return FALSE;
    stack->start = ULongToPtr( wow_teb->DeallocationStack );
    stack->limit = ULongToPtr( wow_teb->Tib.StackLimit );
    stack->end   = ULongToPtr( wow_teb->Tib.StackBase );
    stack->guaranteed = max( wow_teb->GuaranteedStackBytes, min_guaranteed );
    stack->is_wow = TRUE;
    return ((char *)ptr >= stack->start && (char *)ptr < stack->end);
}


/***********************************************************************
 *           grow_thread_stack
 */
static NTSTATUS grow_thread_stack( struct thread_data *data, char *page, struct thread_stack_info *stack_info )
{
    NTSTATUS ret = 0;
    BYTE vprot = VPROT_READ | VPROT_WRITE | VPROT_COMMITTED;

    alloc_pages_vprot( stack_info->start, page - stack_info->start );
    if (page >= stack_info->start + host_page_size + stack_info->guaranteed)
    {
        set_page_vprot( page, host_page_size, vprot );
        set_page_vprot( page - host_page_size, host_page_size, vprot | VPROT_GUARD );
        mprotect_range( page - host_page_size, host_page_size * 2, 0, 0 );
    }
    else  /* inside guaranteed space -> overflow exception */
    {
        page = stack_info->start + host_page_size;
        set_page_vprot( page, stack_info->guaranteed, vprot );
        mprotect_range( page, stack_info->guaranteed, 0, 0 );
        ret = STATUS_STACK_OVERFLOW;
    }
    if (stack_info->is_wow)
    {
        WOW_TEB *wow_teb = get_wow_teb( data->teb );
        wow_teb->Tib.StackLimit = PtrToUlong( page );
    }
    else data->teb->Tib.StackLimit = page;
    return ret;
}


/* Kernel write watch tracks dirty PTEs for other consumers. A physical upload
 * snapshot cannot reset those PTEs, and an alias can write after a reset.
 * For selected ordinary physical mappings, independently trap the first
 * write using Wine's software write-watch bit. Never use both software
 * watches on the same mapping. */
#define MIRROR_ACCESS (VPROT_COMMITTED | VPROT_READ | VPROT_WRITE)
#define MIRROR_WATCHED (MIRROR_ACCESS | VPROT_WRITEWATCH)
static UINT64 mirror_regions[16384];
static unsigned int mirrors_enabled, mirror_io[16384 + 2];
static BOOL mirror_was_armed_locked( const void *addr );

static inline BOOL mirror_possible( UINT_PTR addr )
{
    UINT_PTR key = addr >> 21;

    /* Lossy, monotonic filter for kernel destinations. A hit is never
     * used as evidence about page ownership or content. */
    return !!(__atomic_load_n( &mirror_regions[(key >> 6) % ARRAY_SIZE(mirror_regions)], __ATOMIC_SEQ_CST )
            & (1ull << (key & 63)));
}

/* After consecutive writes, release a short run of fully guarded frames
 * in the same reservation at once. The hint is only used under virtual_mutex.
 * It cannot establish that a page is a mirror or that it is writable. */
static BOOL mirror_unprotect_locked( void *addr )
{
    static UINT_PTR next_frame;
    void *base = ROUND_ADDR( addr, 65535 );
    unsigned int j, size = 65536;
    struct file_view *view;

    if (get_page_vprot( addr ) != MIRROR_WATCHED || !mirror_was_armed_locked( addr )) return FALSE;
    for (j = 0; j < 16; ++j)
        if ((get_page_vprot( (char *)base + j * 4096 ) & ~VPROT_WRITEWATCH) != MIRROR_ACCESS)
        {
            base = ROUND_ADDR( addr, 4095 );
            size = 4096;
            break;
        }
    if (size == 65536 && (UINT_PTR)base == next_frame && (view = find_view( base, size )))
    {
        UINT_PTR end = (UINT_PTR)view->base + view->size;

        while (size < 8 * 65536 && end - (UINT_PTR)base - size >= 65536)
        {
            char *p = (char *)base + size;

            if (!mirror_was_armed_locked( p )) break;
            for (j = 0; j < 16; ++j)
                if (get_page_vprot( p + j * 4096 ) != MIRROR_WATCHED) break;
            if (j != 16) break;
            size += 65536;
        }
    }

    /* Invalidate every physical frame before restoring any write access,
     * including frames that the writer might never reach. */
    mirror_invalidate_range_locked( (UINT_PTR)base, (UINT_PTR)base + size );
    if (mprotect_range( base, size, 0, VPROT_WRITEWATCH )) return FALSE;
    set_page_vprot_bits( base, size, 0, VPROT_WRITEWATCH );
    next_frame = size >= 65536 ? (UINT_PTR)base + size : 0;
    return TRUE;
}

static void mirror_prepare_output_locked( const void *ptr, SIZE_T length )
{
    UINT_PTR first = (UINT_PTR)ptr, end = first + length, p;

    if (!mirrors_enabled || !length || end < first || end > (UINT_PTR)address_space_limit) return;
    for (p = first & ~4095ull; p < end; p += 4096)
        if (get_page_vprot( (void *)p ) == MIRROR_WATCHED) mirror_unprotect_locked( (void *)p );
}

/* Kernel writes do not take guest faults and can return a short successful
 * read at the first protected page. Cover the entire syscall with mirror_io,
 * including calls in flight at first registration. Don't hold virtual_mutex
 * across a blocking syscall. The registrar publishes all regions before
 * checking mirror_io, so either it declines or we see its region. */
static void mirror_prepare_output( const void *ptr, SIZE_T size )
{
    UINT_PTR start = (UINT_PTR)ptr, end = start + size, p;
    sigset_t sigset;

    if (!__atomic_load_n( &mirrors_enabled, __ATOMIC_SEQ_CST ) || !size
            || end < start || end > (UINT_PTR)address_space_limit) return;
    for (p = start & ~2097151ull; p < end; p += 2097152)
        if (mirror_possible( p ))
        {
            server_enter_uninterrupted_section( &virtual_mutex, &sigset );
            mirror_prepare_output_locked( ptr, size );
            server_leave_uninterrupted_section( &virtual_mutex, &sigset );
            break;
        }
}

/* Reserve an output region before testing the filter. Unrelated server
 * replies must not starve enrollment. Collisions only defer enrollment.
 * Ticket 1 covers vectors and ranges straddling a region, zero is inert. */
static unsigned int mirror_output_slot( UINT_PTR addr )
{
    return 2 + ((addr >> 21) & 16383);
}

unsigned int virtual_begin_kernel_write( const void *ptr, SIZE_T size )
{
    UINT_PTR start = (UINT_PTR)ptr, end = start + size;
    unsigned int ticket = 1;

    if (!use_kernel_writewatch || !is_gameos_mode()) return 0;
    if (end > start && (start >> 21) == ((end - 1) >> 21)) ticket = mirror_output_slot( start );
    __atomic_add_fetch( &mirror_io[ticket], 1, __ATOMIC_SEQ_CST );
    mirror_prepare_output( ptr, size );
    return ticket;
}

void virtual_end_kernel_write( unsigned int ticket )
{
    __atomic_sub_fetch( &mirror_io[ticket], 1, __ATOMIC_SEQ_CST );
}

/***********************************************************************
 *           virtual_handle_fault
 */
NTSTATUS virtual_handle_fault( struct thread_data *data, EXCEPTION_RECORD *rec, void *stack )
{
    NTSTATUS ret = STATUS_ACCESS_VIOLATION;
    ULONG_PTR err = rec->ExceptionInformation[0];
    void *addr = (void *)rec->ExceptionInformation[1];
    char *page = ROUND_ADDR( addr, host_page_mask );
    BYTE vprot;

    mutex_lock( &virtual_mutex );  /* no need for signal masking inside signal handler */
    vprot = get_host_page_vprot( page );

#if defined(__APPLE__) && defined(__x86_64__)
    /* Rosetta on Apple Silicon misreports certain write faults as read faults. */
    if (err == EXCEPTION_READ_FAULT && (get_unix_prot( vprot ) & PROT_READ))
    {
        WARN( "treating read fault in a readable page as a write fault, addr %p\n", addr );
        err = EXCEPTION_WRITE_FAULT;
    }
#endif

    if (!is_inside_signal_stack( data, stack ) && (vprot & VPROT_GUARD))
    {
        struct thread_stack_info stack_info;
        if (!is_inside_thread_stack( data, page, &stack_info ))
        {
            set_page_vprot_bits( page, host_page_size, 0, VPROT_GUARD );
            mprotect_range( page, host_page_size, 0, 0 );
            ret = STATUS_GUARD_PAGE_VIOLATION;
        }
        else ret = grow_thread_stack( data, page, &stack_info );
    }
    else if (err == EXCEPTION_WRITE_FAULT)
    {
        if (vprot & VPROT_WRITEWATCH)
        {
            if (mirrors_enabled && vprot == MIRROR_WATCHED && mirror_unprotect_locked( page ))
                ret = STATUS_SUCCESS;
            else if (enable_write_exceptions && is_vprot_exec_write( vprot ) && !data->allow_writes)
            {
                rec->NumberParameters = 3;
                rec->ExceptionInformation[2] = STATUS_EXECUTABLE_MEMORY_WRITE;
                ret = STATUS_IN_PAGE_ERROR;
            }
            else
            {
                set_page_vprot_bits( page, host_page_size, 0, VPROT_WRITEWATCH );
                mprotect_range( page, host_page_size, 0, 0 );
            }
        }
        else if (is_write_exec_fault( page, vprot ))
        {
            mprotect_range( page, host_page_size, 0, VPROT_EXEC );
            ret = STATUS_SUCCESS;
        }
        /* ignore fault if page is writable now */
        if (get_unix_prot( get_host_page_vprot( page )) & PROT_WRITE)
        {
            if ((vprot & VPROT_WRITEWATCH) || is_write_watch_range( page, 1 ) || mirror_was_armed_locked( page ))
                ret = STATUS_SUCCESS;
        }
    }
    else if (err == EXCEPTION_EXECUTE_FAULT)
    {
        if (is_write_exec_fault( page, vprot ))
        {
            mprotect_range( page, host_page_size, 0, VPROT_WRITE | VPROT_WRITECOPY );
            ret = STATUS_SUCCESS;
        }
    }
    mutex_unlock( &virtual_mutex );
    rec->ExceptionCode = ret;
    return ret;
}


/***********************************************************************
 *           virtual_setup_exception
 */
void *virtual_setup_exception( struct thread_data *data, void *stack_ptr, size_t size, EXCEPTION_RECORD *rec )
{
    char *stack = stack_ptr;
    struct thread_stack_info stack_info;

    if (!is_inside_thread_stack( data, stack, &stack_info ))
    {
        if (is_inside_signal_stack( data, stack ))
        {
            ERR( "nested exception on signal stack addr %p stack %p\n", rec->ExceptionAddress, stack );
            abort_thread(1);
        }
        WARN( "exception outside of stack limits addr %p stack %p (%p-%p-%p)\n",
              rec->ExceptionAddress, stack, data->teb->DeallocationStack,
              data->teb->Tib.StackLimit, data->teb->Tib.StackBase );
        return stack - size;
    }

    stack -= size;

    if (stack < stack_info.start + host_page_size)
    {
        /* stack overflow on last page, unrecoverable */
        UINT diff = stack_info.start + host_page_size - stack;
        ERR( "stack overflow %u bytes addr %p stack %p (%p-%p-%p)\n",
             diff, rec->ExceptionAddress, stack, stack_info.start, stack_info.limit, stack_info.end );
        abort_thread(1);
    }
    else if (stack < stack_info.limit)
    {
        char *page = ROUND_ADDR( stack, host_page_mask );
        mutex_lock( &virtual_mutex );  /* no need for signal masking inside signal handler */
        if ((get_host_page_vprot( page ) & VPROT_GUARD) && grow_thread_stack( data, page, &stack_info ))
        {
            rec->ExceptionCode = STATUS_STACK_OVERFLOW;
            rec->NumberParameters = 0;
        }
        mutex_unlock( &virtual_mutex );
    }
#if defined(VALGRIND_MAKE_MEM_UNDEFINED)
    VALGRIND_MAKE_MEM_UNDEFINED( stack, size );
#elif defined(VALGRIND_MAKE_WRITABLE)
    VALGRIND_MAKE_WRITABLE( stack, size );
#endif
    return stack;
}


/***********************************************************************
 *           check_write_access
 *
 * Check if the memory range is writable, temporarily disabling write watches if necessary.
 */
static NTSTATUS check_write_access( void *base, size_t size, BOOL *has_write_watch )
{
    size_t i;
    char *addr = ROUND_ADDR( base, host_page_mask );

    mirror_prepare_output_locked( base, size );

    size = ROUND_SIZE( base, size, host_page_mask );
    for (i = 0; i < size; i += host_page_size)
    {
        BYTE vprot = get_host_page_vprot( addr + i );
        if (vprot & VPROT_WRITEWATCH) *has_write_watch = TRUE;
        if (!(get_unix_prot( vprot & ~VPROT_WRITEWATCH ) & PROT_WRITE))
            return STATUS_INVALID_USER_BUFFER;
    }
    if (*has_write_watch)
        mprotect_range( addr, size, 0, VPROT_WRITEWATCH );  /* temporarily enable write access */
    return STATUS_SUCCESS;
}


/***********************************************************************
 *           virtual_locked_server_call
 */
unsigned int virtual_locked_server_call( void *req_ptr )
{
    struct __server_request_info * const req = req_ptr;
    sigset_t sigset;
    void *addr = req->reply_data;
    data_size_t size = req->u.req.request_header.reply_size;
    BOOL has_write_watch = FALSE;
    unsigned int ret;

    if (!size) return wine_server_call( req_ptr );

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!(ret = check_write_access( addr, size, &has_write_watch )))
    {
        ret = server_call_unlocked( req );
        if (has_write_watch) update_write_watches( addr, size, wine_server_reply_size( req ));
    }
    else memset( &req->u.reply, 0, sizeof(req->u.reply) );
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return ret;
}


/***********************************************************************
 *           virtual_locked_read
 */
ssize_t virtual_locked_read( int fd, void *addr, size_t size )
{
    sigset_t sigset;
    BOOL has_write_watch = FALSE;
    int err = EFAULT;

    unsigned int tracking = virtual_begin_kernel_write( addr, size );
    ssize_t ret;

    ret = read( fd, addr, size );
    if (tracking) virtual_end_kernel_write( tracking );
    if (ret != -1 || use_kernel_writewatch || errno != EFAULT) return ret;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!check_write_access( addr, size, &has_write_watch ))
    {
        ret = read( fd, addr, size );
        err = errno;
        if (has_write_watch) update_write_watches( addr, size, max( 0, ret ));
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    errno = err;
    return ret;
}


/***********************************************************************
 *           virtual_locked_pread
 */
ssize_t virtual_locked_pread( int fd, void *addr, size_t size, off_t offset )
{
    sigset_t sigset;
    BOOL has_write_watch = FALSE;
    int err = EFAULT;

    unsigned int tracking = virtual_begin_kernel_write( addr, size );
    ssize_t ret;

    ret = pread( fd, addr, size, offset );
    if (tracking) virtual_end_kernel_write( tracking );
    if (ret != -1 || use_kernel_writewatch || errno != EFAULT) return ret;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!check_write_access( addr, size, &has_write_watch ))
    {
        ret = pread( fd, addr, size, offset );
        err = errno;
        if (has_write_watch) update_write_watches( addr, size, max( 0, ret ));
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    errno = err;
    return ret;
}


/***********************************************************************
 *           virtual_locked_recvmsg
 */
ssize_t virtual_locked_recvmsg( int fd, struct msghdr *hdr, int flags )
{
    sigset_t sigset;
    size_t i;
    BOOL has_write_watch = FALSE;
    int err = EFAULT;

    unsigned int tracking = virtual_begin_kernel_write( NULL, 0 );
    ssize_t ret;

    if (tracking)
        for (i = 0; i < hdr->msg_iovlen; ++i)
            mirror_prepare_output( hdr->msg_iov[i].iov_base, hdr->msg_iov[i].iov_len );
    ret = recvmsg( fd, hdr, flags );
    if (tracking) virtual_end_kernel_write( tracking );
    if (ret != -1 || use_kernel_writewatch || errno != EFAULT) return ret;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    for (i = 0; i < hdr->msg_iovlen; i++)
        if (check_write_access( hdr->msg_iov[i].iov_base, hdr->msg_iov[i].iov_len, &has_write_watch ))
            break;
    if (i == hdr->msg_iovlen)
    {
        ret = recvmsg( fd, hdr, flags );
        err = errno;
    }
    if (has_write_watch)
        while (i--) update_write_watches( hdr->msg_iov[i].iov_base, hdr->msg_iov[i].iov_len, 0 );

    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    errno = err;
    return ret;
}


/***********************************************************************
 *           virtual_is_valid_code_address
 */
BOOL virtual_is_valid_code_address( const void *addr, SIZE_T size )
{
    struct file_view *view;
    BOOL ret = FALSE;
    sigset_t sigset;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if ((view = find_view( addr, size )))
        ret = !(view->protect & VPROT_SYSTEM);  /* system views are not visible to the app */
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return ret;
}


/***********************************************************************
 *           virtual_check_buffer_for_read
 *
 * Check if a memory buffer can be read, triggering page faults if needed for DIB section access.
 */
BOOL virtual_check_buffer_for_read( const void *ptr, SIZE_T size )
{
    if (!size) return TRUE;
    if (!ptr) return FALSE;

    __TRY
    {
        volatile const char *p = ptr;
        char dummy __attribute__((unused));
        SIZE_T count = size;

        while (count > host_page_size)
        {
            dummy = *p;
            p += host_page_size;
            count -= host_page_size;
        }
        dummy = p[0];
        dummy = p[count - 1];
    }
    __EXCEPT
    {
        return FALSE;
    }
    __ENDTRY
    return TRUE;
}


/***********************************************************************
 *           virtual_check_buffer_for_write
 *
 * Check if a memory buffer can be written to, triggering page faults if needed for write watches.
 */
BOOL virtual_check_buffer_for_write( void *ptr, SIZE_T size )
{
    if (!size) return TRUE;
    if (!ptr) return FALSE;

    __TRY
    {
        volatile char *p = ptr;
        SIZE_T count = size;

        while (count > host_page_size)
        {
            *p |= 0;
            p += host_page_size;
            count -= host_page_size;
        }
        p[0] |= 0;
        p[count - 1] |= 0;
    }
    __EXCEPT
    {
        return FALSE;
    }
    __ENDTRY
    return TRUE;
}


/***********************************************************************
 *           virtual_uninterrupted_read_memory
 *
 * Similar to NtReadVirtualMemory, but without wineserver calls. Moreover
 * permissions are checked before accessing each page, to ensure that no
 * exceptions can happen.
 */
SIZE_T virtual_uninterrupted_read_memory( const void *addr, void *buffer, SIZE_T size )
{
    struct file_view *view;
    sigset_t sigset;
    SIZE_T bytes_read = 0;

    if (!size) return 0;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if ((view = find_view( addr, size )))
    {
        if (!(view->protect & VPROT_SYSTEM))
        {
            while (bytes_read < size && (get_unix_prot( get_host_page_vprot( addr )) & PROT_READ))
            {
                SIZE_T block_size = min( size - bytes_read, host_page_size - ((UINT_PTR)addr & host_page_mask) );
                memcpy( buffer, addr, block_size );

                addr   = (const void *)((const char *)addr + block_size);
                buffer = (void *)((char *)buffer + block_size);
                bytes_read += block_size;
            }
        }
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return bytes_read;
}


/***********************************************************************
 *           virtual_uninterrupted_write_memory
 *
 * Similar to NtWriteVirtualMemory, but without wineserver calls. Moreover
 * permissions are checked before accessing each page, to ensure that no
 * exceptions can happen.
 */
NTSTATUS virtual_uninterrupted_write_memory( void *addr, const void *buffer, SIZE_T size )
{
    BOOL has_write_watch = FALSE;
    sigset_t sigset;
    NTSTATUS ret;

    if (!size) return STATUS_SUCCESS;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!(ret = check_write_access( addr, size, &has_write_watch )))
    {
        memcpy( addr, buffer, size );
        if (has_write_watch) update_write_watches( addr, size, size );
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return ret;
}


/***********************************************************************
 *           virtual_set_force_exec
 *
 * Whether to force exec prot on all views.
 */
void virtual_set_force_exec( BOOL enable )
{
    struct file_view *view;
    sigset_t sigset;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!force_exec_prot != !enable)  /* change all existing views */
    {
        force_exec_prot = enable;

        WINE_RB_FOR_EACH_ENTRY( view, &views_tree, struct file_view, entry )
        {
            /* file mappings are always accessible */
            BYTE commit = is_view_valloc( view ) ? 0 : VPROT_COMMITTED;

            mprotect_range( view->base, view->size, commit, 0 );
        }
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
}


/***********************************************************************
 *           virtual_manage_exec_writes
 */
void virtual_enable_write_exceptions( BOOL enable )
{
    struct file_view *view;
    sigset_t sigset;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!enable_write_exceptions && enable)  /* change all existing views */
    {
        WINE_RB_FOR_EACH_ENTRY( view, &views_tree, struct file_view, entry )
            if (set_page_vprot_exec_write_protect( view->base, view->size ))
                mprotect_range( view->base, view->size, 0, 0 );
    }
    enable_write_exceptions = enable;
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
}


/***********************************************************************
 *             allocate_virtual_memory
 *
 * NtAllocateVirtualMemory[Ex] implementation.
 */
static NTSTATUS allocate_virtual_memory( void **ret, SIZE_T *size_ptr, ULONG type, ULONG protect,
                                         ULONG_PTR limit_low, ULONG_PTR limit_high,
                                         ULONG_PTR align, ULONG attributes )
{
    void *base;
    unsigned int vprot;
    BOOL is_dos_memory = FALSE;
    struct file_view *view;
    sigset_t sigset;
    SIZE_T size = *size_ptr;
    NTSTATUS status = STATUS_SUCCESS;

    /* Round parameters to a page boundary */

    if (is_beyond_limit( 0, size, working_set_limit )) return STATUS_WORKING_SET_LIMIT_RANGE;

    if (*ret)
    {
        if (type & MEM_RESERVE && !(type & MEM_REPLACE_PLACEHOLDER)) /* Round down to 64k boundary */
            base = ROUND_ADDR( *ret, granularity_mask );
        else
            base = ROUND_ADDR( *ret, page_mask );
        size = (((UINT_PTR)*ret + size + page_mask) & ~page_mask) - (UINT_PTR)base;

        /* disallow low 64k, wrap-around and kernel space */
        if (((char *)base < (char *)0x10000) ||
            ((char *)base + size < (char *)base) ||
            is_beyond_limit( base, size, address_space_limit ))
        {
            /* address 1 is magic to mean DOS area */
            if (!base && *ret == (void *)1 && size == 0x110000) is_dos_memory = TRUE;
            else return STATUS_INVALID_PARAMETER;
        }
    }
    else
    {
        base = NULL;
        size = ROUND_SIZE( 0, size, page_mask );
    }

    /* Compute the alloc type flags */

    if (!(type & (MEM_COMMIT | MEM_RESERVE | MEM_RESET))
        || (type & MEM_REPLACE_PLACEHOLDER && !(type & MEM_RESERVE)))
    {
        WARN("called with wrong alloc type flags (%08x) !\n", type);
        return STATUS_INVALID_PARAMETER;
    }
    switch (type & (MEM_PHYSICAL | MEM_LARGE_PAGES))
    {
    case MEM_PHYSICAL:
        if (type & (MEM_COMMIT | MEM_RESET)) return STATUS_INVALID_PARAMETER;
        break;
    case MEM_LARGE_PAGES:
        if (is_gameos_mode())
        {
            if (size & granularity_mask) size = (size + granularity_mask) & ~granularity_mask;
            break;
        }
        if (size & (user_shared_data->LargePageMinimum - 1)) return STATUS_INVALID_PARAMETER;
        if (!(type & MEM_COMMIT)) return STATUS_INVALID_PARAMETER;
        return STATUS_PRIVILEGE_NOT_HELD;
    case MEM_PHYSICAL | MEM_LARGE_PAGES:
        if (size & granularity_mask) return STATUS_INVALID_PARAMETER;
        break;
    }
    if (type & MEM_RESERVE_PLACEHOLDER && (protect != PAGE_NOACCESS)) return STATUS_INVALID_PARAMETER;
    if (!arm64ec_view && (attributes & MEM_EXTENDED_PARAMETER_EC_CODE)) return STATUS_INVALID_PARAMETER;

    /* Reserve the memory */

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    if ((type & MEM_RESERVE) || !base)
    {
        if (!(status = get_vprot_flags( protect, &vprot, FALSE )))
        {
            if (type & MEM_COMMIT) vprot |= VPROT_COMMITTED;
            if (type & MEM_WRITE_WATCH) vprot |= VPROT_WRITEWATCH;
            if (type & MEM_PHYSICAL) vprot |= VPROT_PHYSICAL;
            if (type & MEM_RESERVE_PLACEHOLDER) vprot |= VPROT_PLACEHOLDER | VPROT_FREE_PLACEHOLDER;
            if (protect & PAGE_NOCACHE) vprot |= SEC_NOCACHE;

            if (vprot & VPROT_WRITECOPY) status = STATUS_INVALID_PAGE_PROTECTION;
            else if (is_dos_memory) status = allocate_dos_memory( &view, vprot );
            else status = map_view( &view, base, size, type, vprot, limit_low, limit_high,
                                    align ? align - 1 : granularity_mask );

            if (status == STATUS_SUCCESS)
            {
                base = view->base;
                if (vprot & VPROT_EXEC || needs_force_exec( base )) mprotect_range( base, size, 0, 0 );
            }
        }
    }
    else if (type & MEM_RESET)
    {
        if (!(view = find_view( base, size ))) status = STATUS_NOT_MAPPED_VIEW;
        else if (!madvise( base, size, MADV_DONTNEED ) && (view->gameos_write_watch || read_layout_global))
            watch_layout_changed( (UINT_PTR)base, (UINT_PTR)base + size );
    }
    else  /* commit the pages */
    {
        if (!(view = find_view( base, size ))) status = STATUS_NOT_MAPPED_VIEW;
        else if (view->protect & SEC_FILE) status = STATUS_ALREADY_COMMITTED;
        else if (view->protect & VPROT_FREE_PLACEHOLDER) status = STATUS_CONFLICTING_ADDRESSES;
        else if (!(status = set_protection( view, base, size, protect )) && (view->protect & SEC_RESERVE))
        {
            SERVER_START_REQ( add_mapping_committed_range )
            {
                req->base   = wine_server_client_ptr( view->base );
                req->offset = (char *)base - (char *)view->base;
                req->size   = size;
                wine_server_call( req );
            }
            SERVER_END_REQ;
        }
    }

    if (!status && (attributes & MEM_EXTENDED_PARAMETER_EC_CODE))
    {
        commit_arm64ec_map( view );
        set_arm64ec_range( base, size );
    }

    if (!status) VIRTUAL_DEBUG_DUMP_VIEW( view );

    server_leave_uninterrupted_section( &virtual_mutex, &sigset );

    if (status == STATUS_SUCCESS)
    {
        *ret = base;
        *size_ptr = size;
    }
    else if (status == STATUS_NO_MEMORY)
        ERR( "out of memory for allocation, base %p size %08lx\n", base, size );

    return status;
}


/***********************************************************************
 *             NtAllocateVirtualMemory   (NTDLL.@)
 *             ZwAllocateVirtualMemory   (NTDLL.@)
 */
NTSTATUS WINAPI NtAllocateVirtualMemory( HANDLE process, PVOID *ret, ULONG_PTR zero_bits,
                                         SIZE_T *size_ptr, ULONG type, ULONG protect )
{
    static const ULONG type_mask = MEM_COMMIT | MEM_RESERVE | MEM_RESET | MEM_TOP_DOWN |
                                   MEM_PHYSICAL | MEM_LARGE_PAGES | MEM_WRITE_WATCH;
    ULONG_PTR limit;

    TRACE("%p %p %08lx %x %08x\n", process, *ret, *size_ptr, type, protect );

    if (!*size_ptr) return STATUS_INVALID_PARAMETER;
    if (zero_bits > 21 && zero_bits < 32) return STATUS_INVALID_PARAMETER_3;
    if (zero_bits > 32 && zero_bits < granularity_mask) return STATUS_INVALID_PARAMETER_3;
#ifndef _WIN64
    if (!is_old_wow64() && zero_bits >= 32) return STATUS_INVALID_PARAMETER_3;
#endif
    if (type & ~type_mask) return STATUS_INVALID_PARAMETER;

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;
        unsigned int status;

        if (is_old_wow64() && !zero_bits) zero_bits = ~0u;

        memset( &call, 0, sizeof(call) );

        call.virtual_alloc.type         = APC_VIRTUAL_ALLOC;
        call.virtual_alloc.addr         = wine_server_client_ptr( *ret );
        call.virtual_alloc.size         = *size_ptr;
        call.virtual_alloc.zero_bits    = zero_bits;
        call.virtual_alloc.op_type      = type;
        call.virtual_alloc.prot         = protect;
        status = server_queue_process_apc( process, &call, &result );
        if (status != STATUS_SUCCESS) return status;

        if (result.virtual_alloc.status == STATUS_SUCCESS)
        {
            *ret      = wine_server_get_ptr( result.virtual_alloc.addr );
            *size_ptr = result.virtual_alloc.size;
        }
        else
        {
            WARN( "cross-process allocation failed, process=%p base=%p size=%08lx status=%08x",
                  process, *ret, *size_ptr, result.virtual_alloc.status );
        }
        return result.virtual_alloc.status;
    }

    if (!*ret)
        limit = get_zero_bits_limit( zero_bits );
    else
        limit = 0;

    return allocate_virtual_memory( ret, size_ptr, type, protect, 0, limit, 0, 0 );
}


static NTSTATUS get_extended_params( const MEM_EXTENDED_PARAMETER *parameters, ULONG count,
                                     ULONG_PTR *limit_low, ULONG_PTR *limit_high, ULONG_PTR *align,
                                     ULONG *attributes, USHORT *machine )
{
    ULONG i, present = 0;

    if (count && !parameters) return STATUS_INVALID_PARAMETER;

    for (i = 0; i < count; ++i)
    {
        if (parameters[i].Type >= 32) return STATUS_INVALID_PARAMETER;
        if (present & (1u << parameters[i].Type)) return STATUS_INVALID_PARAMETER;
        present |= 1u << parameters[i].Type;

        switch (parameters[i].Type)
        {
        case MemExtendedParameterAddressRequirements:
        {
            MEM_ADDRESS_REQUIREMENTS *r = parameters[i].Pointer;

            if (r->Alignment)
            {
                if ((r->Alignment & (r->Alignment - 1)) || r->Alignment - 1 < granularity_mask)
                {
                    WARN( "Invalid alignment %lu.\n", r->Alignment );
                    return STATUS_INVALID_PARAMETER;
                }
                *align = r->Alignment;
            }
            if (r->LowestStartingAddress)
            {
                *limit_low = (ULONG_PTR)r->LowestStartingAddress;
                if (*limit_low >= (ULONG_PTR)user_space_limit || (*limit_low & granularity_mask))
                {
                    WARN( "Invalid limit %p.\n", r->LowestStartingAddress );
                    return STATUS_INVALID_PARAMETER;
                }
            }
            if (r->HighestEndingAddress)
            {
                *limit_high = (ULONG_PTR)r->HighestEndingAddress;
                if (*limit_high > (ULONG_PTR)user_space_limit ||
                    *limit_high <= *limit_low ||
                    ((*limit_high + 1) & (page_mask - 1)))
                {
                    WARN( "Invalid limit %p.\n", r->HighestEndingAddress );
                    return STATUS_INVALID_PARAMETER;
                }
            }
            break;
        }

        case MemExtendedParameterAttributeFlags:
            *attributes = parameters[i].ULong;
            break;

        case MemExtendedParameterImageMachine:
            *machine = parameters[i].ULong;
            break;

        case MemExtendedParameterNumaNode:
        case MemExtendedParameterPartitionHandle:
        case MemExtendedParameterUserPhysicalHandle:
            TRACE( "Accepting extended parameter type %d (val=%s).\n",
                   parameters[i].Type, wine_dbgstr_longlong( parameters[i].ULong64 ) );
            break;

        default:
            WARN( "Invalid parameter type %u\n", parameters[i].Type );
            return STATUS_INVALID_PARAMETER;
        }
    }
    return STATUS_SUCCESS;
}


/***********************************************************************
 *             NtAllocateVirtualMemoryEx   (NTDLL.@)
 *             ZwAllocateVirtualMemoryEx   (NTDLL.@)
 */
NTSTATUS WINAPI NtAllocateVirtualMemoryEx( HANDLE process, PVOID *ret, SIZE_T *size_ptr, ULONG type,
                                           ULONG protect, MEM_EXTENDED_PARAMETER *parameters,
                                           ULONG count )
{
    static const ULONG type_mask = MEM_COMMIT | MEM_RESERVE | MEM_RESET | MEM_TOP_DOWN |
                                   MEM_PHYSICAL | MEM_LARGE_PAGES | MEM_WRITE_WATCH |
                                   MEM_RESERVE_PLACEHOLDER | MEM_REPLACE_PLACEHOLDER;
    ULONG_PTR limit_low = 0;
    ULONG_PTR limit_high = 0;
    ULONG_PTR align = 0;
    ULONG attributes = 0;
    USHORT machine = 0;
    unsigned int status;

    TRACE( "%p %p %08lx %x %08x %p %u\n",
          process, *ret, *size_ptr, type, protect, parameters, count );

    status = get_extended_params( parameters, count, &limit_low, &limit_high,
                                  &align, &attributes, &machine );
    if (status) return status;

    if (type & ~type_mask) return STATUS_INVALID_PARAMETER;
    if (*ret && (align || limit_low || limit_high)) return STATUS_INVALID_PARAMETER;
    if (!*size_ptr) return STATUS_INVALID_PARAMETER;

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        if (is_old_wow64() && !limit_high && !*ret) limit_high = ~0u;

        memset( &call, 0, sizeof(call) );

        call.virtual_alloc_ex.type         = APC_VIRTUAL_ALLOC_EX;
        call.virtual_alloc_ex.addr         = wine_server_client_ptr( *ret );
        call.virtual_alloc_ex.size         = *size_ptr;
        call.virtual_alloc_ex.limit_low    = limit_low;
        call.virtual_alloc_ex.limit_high   = limit_high;
        call.virtual_alloc_ex.align        = align;
        call.virtual_alloc_ex.op_type      = type;
        call.virtual_alloc_ex.prot         = protect;
        call.virtual_alloc_ex.attributes   = attributes;
        status = server_queue_process_apc( process, &call, &result );
        if (status != STATUS_SUCCESS) return status;

        if (result.virtual_alloc_ex.status == STATUS_SUCCESS)
        {
            *ret      = wine_server_get_ptr( result.virtual_alloc_ex.addr );
            *size_ptr = result.virtual_alloc_ex.size;
        }
        return result.virtual_alloc_ex.status;
    }

    return allocate_virtual_memory( ret, size_ptr, type, protect,
                                    limit_low, limit_high, align, attributes );
}


/***********************************************************************
 *             NtFreeVirtualMemory   (NTDLL.@)
 *             ZwFreeVirtualMemory   (NTDLL.@)
 */
NTSTATUS WINAPI NtFreeVirtualMemory( HANDLE process, PVOID *addr_ptr, SIZE_T *size_ptr, ULONG type )
{
    struct file_view *view;
    char *base;
    sigset_t sigset;
    unsigned int status = STATUS_SUCCESS;
    LPVOID addr = *addr_ptr;
    SIZE_T size = *size_ptr;

    TRACE("%p %p %08lx %x\n", process, addr, size, type );

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        memset( &call, 0, sizeof(call) );

        call.virtual_free.type      = APC_VIRTUAL_FREE;
        call.virtual_free.addr      = wine_server_client_ptr( addr );
        call.virtual_free.size      = size;
        call.virtual_free.op_type   = type;
        status = server_queue_process_apc( process, &call, &result );
        if (status != STATUS_SUCCESS) return status;

        if (result.virtual_free.status == STATUS_SUCCESS)
        {
            *addr_ptr = wine_server_get_ptr( result.virtual_free.addr );
            *size_ptr = result.virtual_free.size;
        }
        return result.virtual_free.status;
    }

    /* Fix the parameters */

    if (size) size = ROUND_SIZE( addr, size, page_mask );
    base = ROUND_ADDR( addr, page_mask );

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    /* avoid freeing the DOS area when a broken app passes a NULL pointer */
    if (!base)
    {
#ifndef _WIN64
        /* address 1 is magic to mean release reserved space */
        if (addr == (void *)1 && !size && type == MEM_RELEASE) virtual_release_address_space();
        else
#endif
        status = STATUS_INVALID_PARAMETER;
    }
    else if (!(view = find_view( base, 0 ))) status = STATUS_MEMORY_NOT_ALLOCATED;
    else if (!is_view_valloc( view )) status = STATUS_INVALID_PARAMETER;
    else if (!size && base != view->base) status = STATUS_FREE_VM_NOT_AT_BASE;
    else if ((char *)view->base + view->size - base < size && !(type & MEM_COALESCE_PLACEHOLDERS))
             status = STATUS_UNABLE_TO_FREE_VM;
    else switch (type)
    {
    case MEM_DECOMMIT:
        status = decommit_pages( view, base, size );
        break;
    case MEM_RELEASE:
        if (!size) size = view->size;
        status = free_pages( view, base, size );
        break;
    case MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER:
        status = free_pages_preserve_placeholder( view, base, size );
        break;
    case MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS:
        status = coalesce_placeholders( view, base, size );
        break;
    case MEM_COALESCE_PLACEHOLDERS:
        status = STATUS_INVALID_PARAMETER_4;
        break;
    default:
        status = STATUS_INVALID_PARAMETER;
        break;
    }

    if (status == STATUS_SUCCESS)
    {
        *addr_ptr = base;
        *size_ptr = size;
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}


/***********************************************************************
 *             NtProtectVirtualMemory   (NTDLL.@)
 *             ZwProtectVirtualMemory   (NTDLL.@)
 */
NTSTATUS WINAPI NtProtectVirtualMemory( HANDLE process, PVOID *addr_ptr, SIZE_T *size_ptr,
                                        ULONG new_prot, ULONG *old_prot )
{
    struct file_view *view;
    sigset_t sigset;
    unsigned int status = STATUS_SUCCESS;
    char *base;
    BYTE vprot;
    SIZE_T size = *size_ptr;
    LPVOID addr = *addr_ptr;
    DWORD old;

    TRACE("%p %p %08lx %08x\n", process, addr, size, new_prot );

    if (!old_prot)
        return STATUS_ACCESS_VIOLATION;

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        memset( &call, 0, sizeof(call) );

        call.virtual_protect.type = APC_VIRTUAL_PROTECT;
        call.virtual_protect.addr = wine_server_client_ptr( addr );
        call.virtual_protect.size = size;
        call.virtual_protect.prot = new_prot;
        status = server_queue_process_apc( process, &call, &result );
        if (status != STATUS_SUCCESS) return status;

        if (result.virtual_protect.status == STATUS_SUCCESS)
        {
            *addr_ptr = wine_server_get_ptr( result.virtual_protect.addr );
            *size_ptr = result.virtual_protect.size;
            *old_prot = result.virtual_protect.prot;
        }
        else *old_prot = PAGE_NOACCESS;
        return result.virtual_protect.status;
    }

    /* Fix the parameters */

    size = ROUND_SIZE( addr, size, page_mask );
    base = ROUND_ADDR( addr, page_mask );

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    if ((view = find_view( base, size )))
    {
        /* Make sure all the pages are committed */
        if (get_committed_size( view, base, size, &vprot, VPROT_COMMITTED ) >= size && (vprot & VPROT_COMMITTED))
        {
            old = get_win32_prot( vprot, view->protect );
            status = set_protection( view, base, size, new_prot );
        }
        else status = STATUS_NOT_COMMITTED;
    }
    else status = STATUS_INVALID_PARAMETER;

    if (!status) VIRTUAL_DEBUG_DUMP_VIEW( view );

    server_leave_uninterrupted_section( &virtual_mutex, &sigset );

    if (status == STATUS_SUCCESS)
    {
        *addr_ptr = base;
        *size_ptr = size;
        *old_prot = old;
    }
    else *old_prot = PAGE_NOACCESS;
    return status;
}


static struct file_view *get_memory_region_size( char *base, char **region_start, char **region_end,
                                                 BOOL *fake_reserved )
{
    struct wine_rb_entry *ptr;
    struct file_view *view;

    *fake_reserved = FALSE;
    *region_start = NULL;
    *region_end = working_set_limit;

    ptr = views_tree.root;
    while (ptr)
    {
        view = WINE_RB_ENTRY_VALUE( ptr, struct file_view, entry );
        if ((char *)view->base > base)
        {
            *region_end = view->base;
            ptr = ptr->left;
        }
        else if ((char *)view->base + view->size <= base)
        {
            *region_start = (char *)view->base + view->size;
            ptr = ptr->right;
        }
        else
        {
            *region_start = view->base;
            *region_end = (char *)view->base + view->size;
            return view;
        }
    }
#ifdef __i386__
    {
        char *next, *end;
        size_t size;
        unsigned int area = find_mem_area( base );

        /* on i386, check free space for host allocations so that the app
         * doesn't believe it's fully available */

        if (mem_area_state( area ) != AREA_FREE)
        {
            *region_start = max( *region_start, (char *)mem_area_base( area ));
            *region_end   = min( *region_end, (char *)mem_area_end( area ));
            return NULL;
        }
        if (mem_area_end( area ) <= address_space_start)
        {
            *region_end = min( *region_end, (char *)mem_area_end( area + 1 ));
            return NULL;
        }

        end = min( *region_end, (char *)mem_area_end( area ));

        /* report the remaining part of the 64K after the view as free */
        if ((UINT_PTR)*region_start & granularity_mask)
        {
            next = (char *)ROUND_ADDR( *region_start, granularity_mask ) + granularity_mask + 1;
            if (base < next) goto is_free;
        }

        next = ROUND_ADDR( base, granularity_mask );
        size = min( end - next, granularity_mask + 1 );
        if (anon_mmap_tryfixed( next, size, PROT_NONE, MAP_NORESERVE ) == MAP_FAILED)
        {
            /* not free, look for the next free 64k block */
            for (next += size; next < end; next += size)
            {
                size = min( end - next, granularity_mask + 1 );
                if (anon_mmap_tryfixed( next, size, PROT_NONE, MAP_NORESERVE ) == MAP_FAILED) continue;
                munmap( next, size );
                break;
            }
            *region_start = base;
            *region_end = next;
            *fake_reserved = TRUE;
            return NULL;
        }

        *region_start = next;
        munmap( next, size );
        next += size;

     is_free:
        /* free region, bisect the total free size */
        size = end - next;
        while (size)
        {
            if (anon_mmap_tryfixed( next, size, PROT_NONE, MAP_NORESERVE ) != MAP_FAILED)
            {
                munmap( next, size );
                next += size;
                size = end - next;
            }
            else size = (size / 2) & ~granularity_mask;
        }
        /* also include the next area if it's not allocated */
        if (next == mem_area_end( area ) && mem_area_state( area + 1 ) == AREA_RESERVED)
            next = mem_area_end( area + 1 );
        *region_end = min( next, *region_end );
    }
#endif
    return NULL;
}


static BOOL watch_plan_current( UINT64 gen, UINT64 first_page, UINT64 end_page,
        const struct gameos_watch_sliced_range *ranges, ULONG count,
        const struct gameos_watch_span *spans, ULONG span_count );

/* A protection change in another allocation need not discard a long uniform
 * run. Include the first differing page in the proof: it could now match,
 * extending the run. Without a layout journal use the global stamp alone. */
static BOOL query_run_current( struct file_view *view, char *base )
{
    struct gameos_watch_span span;

    if (!view->query_run_end || base >= view->query_run_end) return FALSE;
    if (view->query_run_gen == vprot_gen) return TRUE;
    if (!view->query_run_layout || view->query_run_end - view->query_run_start < 256 * page_size)
        return FALSE;
    span.start = (UINT_PTR)view->query_run_start;
    span.end = (UINT_PTR)view->query_run_end;
    if (span.end < (UINT_PTR)view->base + view->size) span.end += page_size;
    if (!watch_plan_current( view->query_run_layout, span.start, span.end, NULL, 0, &span, 1 ))
        return FALSE;
    view->query_run_layout = watch_layout_gen;
    view->query_run_gen = vprot_gen;
    return TRUE;
}

static unsigned int fill_basic_memory_info( const void *addr, MEMORY_BASIC_INFORMATION *info )
{
    char *base, *alloc_base, *alloc_end;
    struct file_view *view;
    BOOL fake_reserved;
    sigset_t sigset;

    base = ROUND_ADDR( addr, page_mask );

    if (is_beyond_limit( base, 1, working_set_limit )) return STATUS_INVALID_PARAMETER;

    /* Find the view containing the address */

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    view = get_memory_region_size( base, &alloc_base, &alloc_end, &fake_reserved );

    /* Fill the info structure */

    info->BaseAddress = base;
    info->RegionSize  = alloc_end - base;

    if (!view)
    {
        if (fake_reserved)
        {
            info->State             = MEM_RESERVE;
            info->Protect           = PAGE_NOACCESS;
            info->AllocationBase    = alloc_base;
            info->AllocationProtect = PAGE_NOACCESS;
            info->Type              = MEM_PRIVATE;
        }
        else
        {
            info->State             = MEM_FREE;
            info->Protect           = PAGE_NOACCESS;
            info->AllocationBase    = 0;
            info->AllocationProtect = 0;
            info->Type              = 0;
        }
    }
    else
    {
        BYTE vprot;
        BOOL current = query_run_current( view, base );

        info->AllocationBase = alloc_base;
        if (current && base >= view->query_run_start)
        {
            /* Every page in the run shares one masked protection byte, and the run ends at
             * the same address wherever it is entered, so this is the answer the scan would
             * have produced. get_win32_prot() and the State test below only read bits that
             * the ~VPROT_WRITEWATCH mask compares, so the whole run maps to one result. */
            info->RegionSize = view->query_run_end - base;
            vprot = view->query_run_vprot;
        }
        else
        {
            /* A backwards query needs only the prefix up to a known run. */
            SIZE_T limit = current ? view->query_run_start - base : ~(size_t)0;

            info->RegionSize = get_committed_size( view, base, limit, &vprot, ~VPROT_WRITEWATCH );
            if (current && info->RegionSize == limit && !((vprot ^ view->query_run_vprot) & ~VPROT_WRITEWATCH))
                info->RegionSize = view->query_run_end - base;
            /* SEC_RESERVE sizes come from the server and can change with no local
             * protection change, so vprot_gen cannot vouch for them. */
            if (!(view->protect & SEC_RESERVE))
            {
                view->query_run_start = base;
                view->query_run_end   = base + info->RegionSize;
                view->query_run_vprot = vprot;
                view->query_run_gen   = vprot_gen;
                view->query_run_layout = watch_layout_gen;
            }
        }
        info->State = (vprot & VPROT_COMMITTED) ? MEM_COMMIT : MEM_RESERVE;
        info->Protect = (vprot & VPROT_COMMITTED) ? get_win32_prot( vprot, view->protect ) : 0;
        info->AllocationProtect = get_win32_prot( view->protect, view->protect );
        if (view->protect & SEC_IMAGE) info->Type = MEM_IMAGE;
        else if (view->protect & (SEC_FILE | SEC_RESERVE | SEC_COMMIT)) info->Type = MEM_MAPPED;
        else info->Type = MEM_PRIVATE;
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );

    return STATUS_SUCCESS;
}

/* get basic information about a memory block */
static unsigned int get_basic_memory_info( HANDLE process, LPCVOID addr,
                                           MEMORY_BASIC_INFORMATION *info,
                                           SIZE_T len, SIZE_T *res_len )
{
    unsigned int status;

    if (len < sizeof(*info))
        return STATUS_INFO_LENGTH_MISMATCH;

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        memset( &call, 0, sizeof(call) );

        call.virtual_query.type = APC_VIRTUAL_QUERY;
        call.virtual_query.addr = wine_server_client_ptr( addr );
        status = server_queue_process_apc( process, &call, &result );
        if (status != STATUS_SUCCESS) return status;

        if (result.virtual_query.status == STATUS_SUCCESS)
        {
            info->BaseAddress       = wine_server_get_ptr( result.virtual_query.base );
            info->AllocationBase    = wine_server_get_ptr( result.virtual_query.alloc_base );
            info->RegionSize        = result.virtual_query.size;
            info->Protect           = result.virtual_query.prot;
            info->AllocationProtect = result.virtual_query.alloc_prot;
            info->State             = (DWORD)result.virtual_query.state << 12;
            info->Type              = (DWORD)result.virtual_query.alloc_type << 16;
#ifndef _WIN64
            if (result.virtual_query.base >= ~granularity_mask) return STATUS_INVALID_PARAMETER;
            if ((result.virtual_query.base + result.virtual_query.size) >> 32)  /* overflow */
                info->RegionSize = ~granularity_mask - result.virtual_query.base;
#endif
            if (res_len) *res_len = sizeof(*info);
        }
        return result.virtual_query.status;
    }

    if ((status = fill_basic_memory_info( addr, info ))) return status;

    if (res_len) *res_len = sizeof(*info);
    return STATUS_SUCCESS;
}

static unsigned int get_memory_region_info( HANDLE process, LPCVOID addr, MEMORY_REGION_INFORMATION *info,
                                            SIZE_T len, SIZE_T *res_len )
{
    char *base, *region_start, *region_end;
    struct file_view *view;
    BYTE vprot, vprot_mask;
    BOOL fake_reserved;
    sigset_t sigset;
    SIZE_T size;

    if (len < FIELD_OFFSET(MEMORY_REGION_INFORMATION, CommitSize))
        return STATUS_INFO_LENGTH_MISMATCH;

    if (process != NtCurrentProcess())
    {
        FIXME("Unimplemented for other processes.\n");
        return STATUS_NOT_IMPLEMENTED;
    }

    base = ROUND_ADDR( addr, page_mask );

    if (is_beyond_limit( base, 1, working_set_limit )) return STATUS_INVALID_PARAMETER;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    if ((view = get_memory_region_size( base, &region_start, &region_end, &fake_reserved )))
    {
        info->AllocationBase = view->base;
        info->AllocationProtect = get_win32_prot( view->protect, view->protect );
        info->RegionType = 0; /* FIXME */
        if (len >= FIELD_OFFSET(MEMORY_REGION_INFORMATION, CommitSize))
            info->RegionSize = view->size;
        if (len >= FIELD_OFFSET(MEMORY_REGION_INFORMATION, PartitionId))
        {
            base = region_start;
            info->CommitSize = 0;
            vprot_mask = VPROT_COMMITTED;
            if (!is_view_valloc( view )) vprot_mask |= PAGE_WRITECOPY;
            while (base != region_end &&
                   (size = get_committed_size( view, base, ~(size_t)0, &vprot, vprot_mask )))
            {
                if ((vprot & vprot_mask) == vprot_mask) info->CommitSize += size;
                base += size;
            }
        }
    }
    else
    {
        if (!fake_reserved)
        {
            server_leave_uninterrupted_section( &virtual_mutex, &sigset );
            return STATUS_INVALID_ADDRESS;
        }
        info->AllocationBase = region_start;
        info->AllocationProtect = PAGE_NOACCESS;
        info->RegionType = 0; /* FIXME */
        info->RegionSize = region_end - region_start;
        info->CommitSize = 0;
    }

    server_leave_uninterrupted_section( &virtual_mutex, &sigset );

    if (res_len) *res_len = sizeof(*info);
    return STATUS_SUCCESS;
}

struct working_set_info_ref
{
    char *addr;
    SIZE_T orig_index;
};

#if defined(HAVE_LIBPROCSTAT)
struct fill_working_set_info_data
{
    struct procstat *pstat;
    struct kinfo_proc *kip;
    unsigned int vmentry_count;
    struct kinfo_vmentry *vmentries;
};

static void init_fill_working_set_info_data( struct fill_working_set_info_data *d, char *end )
{
    unsigned int proc_count;

    d->kip = NULL;
    d->vmentry_count = 0;
    d->vmentries = NULL;

    if ((d->pstat = procstat_open_sysctl()))
        d->kip = procstat_getprocs( d->pstat, KERN_PROC_PID, getpid(), &proc_count );
    if (d->kip)
        d->vmentries = procstat_getvmmap( d->pstat, d->kip, &d->vmentry_count );
    if (!d->vmentries)
        WARN( "couldn't get process vmmap, errno %d\n", errno );
}

static void free_fill_working_set_info_data( struct fill_working_set_info_data *d )
{
    if (d->vmentries)
        procstat_freevmmap( d->pstat, d->vmentries );
    if (d->kip)
        procstat_freeprocs( d->pstat, d->kip );
    if (d->pstat)
        procstat_close( d->pstat );
}

static void fill_working_set_info( struct fill_working_set_info_data *d, struct file_view *view, BYTE vprot,
                                   struct working_set_info_ref *ref, SIZE_T count,
                                   MEMORY_WORKING_SET_EX_INFORMATION *info )
{
    SIZE_T i;
    int j;

    for (i = 0; i < count; ++i)
    {
        MEMORY_WORKING_SET_EX_INFORMATION *p = &info[ref[i].orig_index];
        struct kinfo_vmentry *entry = NULL;

        for (j = 0; j < d->vmentry_count; j++)
        {
            if (d->vmentries[j].kve_start <= (ULONG_PTR)p->VirtualAddress && (ULONG_PTR)p->VirtualAddress <= d->vmentries[j].kve_end)
            {
                entry = &d->vmentries[j];
                break;
            }
        }

        p->VirtualAttributes.Valid = !(vprot & VPROT_GUARD) && (vprot & 0x0f) && entry && entry->kve_type != KVME_TYPE_SWAP;
        p->VirtualAttributes.Shared = !is_view_valloc( view );
        if (p->VirtualAttributes.Shared && p->VirtualAttributes.Valid)
            p->VirtualAttributes.ShareCount = 1; /* FIXME */
        if (p->VirtualAttributes.Valid)
            p->VirtualAttributes.Win32Protection = get_win32_prot( vprot, view->protect );
    }
}
#else
static int pagemap_fd = -2;

struct fill_working_set_info_data
{
    UINT64 pm_buffer[256];
    SIZE_T buffer_start;
    ssize_t buffer_len;
    SIZE_T end_page;
};

static void init_fill_working_set_info_data( struct fill_working_set_info_data *d, char *end )
{
    d->buffer_start = 0;
    d->buffer_len = 0;
    d->end_page = (UINT_PTR)end / host_page_size;
    memset( d->pm_buffer, 0, sizeof(d->pm_buffer) );

    if (pagemap_fd != -2) return;

#ifdef O_CLOEXEC
    if ((pagemap_fd = open( "/proc/self/pagemap", O_RDONLY | O_CLOEXEC, 0 )) == -1 && errno == EINVAL)
#endif
        pagemap_fd = open( "/proc/self/pagemap", O_RDONLY, 0 );

    if (pagemap_fd == -1) WARN( "unable to open /proc/self/pagemap\n" );
    else fcntl(pagemap_fd, F_SETFD, FD_CLOEXEC);  /* in case O_CLOEXEC isn't supported */
}

static void free_fill_working_set_info_data( struct fill_working_set_info_data *d )
{
}

static void fill_working_set_info( struct fill_working_set_info_data *d, struct file_view *view, BYTE vprot,
                                   struct working_set_info_ref *ref, SIZE_T count,
                                   MEMORY_WORKING_SET_EX_INFORMATION *info )
{
    MEMORY_WORKING_SET_EX_INFORMATION *p;
    UINT64 pagemap;
    SIZE_T i, page;
    ssize_t len;

    for (i = 0; i < count; ++i)
    {
        page = (UINT_PTR)ref[i].addr / host_page_size;
        p = &info[ref[i].orig_index];

        assert(page >= d->buffer_start);
        if (page >= d->buffer_start + d->buffer_len)
        {
            d->buffer_start = page;
            len = min( sizeof(d->pm_buffer), (d->end_page - page) * sizeof(pagemap) );
            if (pagemap_fd != -1)
            {
                d->buffer_len = pread( pagemap_fd, d->pm_buffer, len, page * sizeof(pagemap) );
                if (d->buffer_len != len)
                {
                    d->buffer_len = max( d->buffer_len, 0 );
                    memset( d->pm_buffer + d->buffer_len / sizeof(pagemap), 0, len - d->buffer_len );
                }
            }
            d->buffer_len = len / sizeof(pagemap);
        }
        pagemap = d->pm_buffer[page - d->buffer_start];

        p->VirtualAttributes.Valid = !(vprot & VPROT_GUARD) && (vprot & 0x0f) && (pagemap >> 63);
        p->VirtualAttributes.Shared = !is_view_valloc( view ) && ((pagemap >> 61) & 1);
        if (p->VirtualAttributes.Shared && p->VirtualAttributes.Valid)
            p->VirtualAttributes.ShareCount = 1; /* FIXME */
        if (p->VirtualAttributes.Valid)
            p->VirtualAttributes.Win32Protection = get_win32_prot( vprot, view->protect );
    }
}
#endif

static int compare_working_set_info_ref( const void *a, const void *b )
{
    const struct working_set_info_ref *r1 = a, *r2 = b;

    if (r1->addr < r2->addr) return -1;
    return r1->addr > r2->addr;
}

static NTSTATUS get_working_set_ex( HANDLE process, LPCVOID addr,
                                    MEMORY_WORKING_SET_EX_INFORMATION *info,
                                    SIZE_T len, SIZE_T *res_len )
{
    struct working_set_info_ref ref_buffer[256], *ref = ref_buffer, *r;
    struct fill_working_set_info_data data;
    char *start, *end;
    SIZE_T i, count;
    struct file_view *view, *prev_view;
    sigset_t sigset;
    BYTE vprot;

    if (process != NtCurrentProcess())
    {
        FIXME( "(process=%p,addr=%p) Unimplemented information class: MemoryWorkingSetExInformation\n", process, addr );
        return STATUS_INVALID_INFO_CLASS;
    }

    if (len < sizeof(*info)) return STATUS_INFO_LENGTH_MISMATCH;

    count = len / sizeof(*info);

    if (count > ARRAY_SIZE(ref_buffer)) ref = malloc( count * sizeof(*ref) );
    for (i = 0; i < count; ++i)
    {
        ref[i].orig_index = i;
        ref[i].addr = ROUND_ADDR( info[i].VirtualAddress, page_mask );
        info[i].VirtualAttributes.Flags = 0;
    }
    qsort( ref, count, sizeof(*ref), compare_working_set_info_ref );
    start = ref[0].addr;
    end = ref[count - 1].addr + page_size;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    init_fill_working_set_info_data( &data, end );

    view = find_view_range( start, end - start );
    while (view && (char *)view->base > start)
    {
        prev_view = RB_ENTRY_VALUE( rb_prev( &view->entry ), struct file_view, entry );
        if (!prev_view || (char *)prev_view->base + prev_view->size <= start) break;
        view = prev_view;
    }

    r = ref;
    while (view && (char *)view->base < end)
    {
        if (start < (char *)view->base) start = view->base;
        while (r != ref + count && r->addr < start) ++r;
        while (start != (char *)view->base + view->size && r != ref + count
               && r->addr < (char *)view->base + view->size)
        {
            start += get_committed_size( view, start, end - start, &vprot, ~VPROT_WRITEWATCH );
            i = 0;
            while (r + i != ref + count && r[i].addr < start) ++i;
            if (vprot & VPROT_COMMITTED) fill_working_set_info( &data, view, vprot, r, i, info );
            r += i;
        }
        if (r == ref + count) break;
        view = RB_ENTRY_VALUE( rb_next( &view->entry ), struct file_view, entry );
    }

    free_fill_working_set_info_data( &data );
    if (ref != ref_buffer) free( ref );
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );

    if (res_len)
        *res_len = len;
    return STATUS_SUCCESS;
}

static unsigned int read_nt_symlink( UNICODE_STRING *name, WCHAR *target, DWORD size )
{
    unsigned int status;
    OBJECT_ATTRIBUTES attr;
    HANDLE handle;

    attr.Length = sizeof(attr);
    attr.RootDirectory = 0;
    attr.Attributes = OBJ_CASE_INSENSITIVE;
    attr.ObjectName = name;
    attr.SecurityDescriptor = NULL;
    attr.SecurityQualityOfService = NULL;

    if (!(status = NtOpenSymbolicLinkObject( &handle, SYMBOLIC_LINK_QUERY, &attr )))
    {
        UNICODE_STRING targetW;
        targetW.Buffer = target;
        targetW.MaximumLength = (size - 1) * sizeof(WCHAR);
        status = NtQuerySymbolicLinkObject( handle, &targetW, NULL );
        if (!status) target[targetW.Length / sizeof(WCHAR)] = 0;
        NtClose( handle );
    }
    return status;
}

static unsigned int follow_device_symlink( WCHAR *name, SIZE_T max_path_len, WCHAR *buffer,
                                           SIZE_T buffer_len, SIZE_T *current_path_len )
{
    WCHAR *p;
    unsigned int status = STATUS_SUCCESS;
    SIZE_T devname_len = 6 * sizeof(WCHAR); // e.g. \??\C:
    UNICODE_STRING devname;
    SIZE_T target_len;

    if (*current_path_len > buffer_len) return STATUS_INVALID_PARAMETER;

    if (*current_path_len >= devname_len && buffer[devname_len / sizeof(WCHAR) - 1] == ':') {
        devname.Buffer = buffer;
        devname.Length = devname_len;

        p = buffer + (*current_path_len / sizeof(WCHAR));
        if (!(status = read_nt_symlink( &devname, p, (buffer_len - *current_path_len) / sizeof(WCHAR) )))
        {
            *current_path_len -= devname_len; // skip the device name
            target_len = lstrlenW(p) * sizeof(WCHAR);
            *current_path_len += target_len;

            if (*current_path_len <= max_path_len)
            {
                memcpy( name, p, target_len );
                p = buffer + devname_len / sizeof(WCHAR);
                memcpy( name + target_len / sizeof(WCHAR), p, *current_path_len - target_len);
            }
            else status = STATUS_BUFFER_OVERFLOW;
        }
    }
    else if (*current_path_len <= max_path_len) {
        memcpy( name, buffer, *current_path_len );
    }
    else status = STATUS_BUFFER_OVERFLOW;

    return status;
}

static unsigned int get_memory_section_name( HANDLE process, LPCVOID addr,
                                             MEMORY_SECTION_NAME *info, SIZE_T len, SIZE_T *ret_len )
{
    SIZE_T current_path_len, max_path_len = 0;
    // buffer to hold the path + 6 chars devname (e.g. \??\C:)
    SIZE_T buffer_len = (MAX_PATH + 6) * sizeof(WCHAR);
    WCHAR *buffer = NULL;
    unsigned int status;

    if (!info) return STATUS_ACCESS_VIOLATION;
    if (!(buffer = malloc( buffer_len ))) return STATUS_NO_MEMORY;
    if (len > sizeof(*info) + sizeof(WCHAR))
    {
        max_path_len = len - sizeof(*info) - sizeof(WCHAR); // dont count null char
    }

    SERVER_START_REQ( get_mapping_filename )
    {
        req->process = wine_server_obj_handle( process );
        req->addr = wine_server_client_ptr( addr );
        wine_server_set_reply( req, buffer, MAX_PATH );
        status = wine_server_call( req );
        if (!status)
        {
            current_path_len = reply->len;
            status = follow_device_symlink( (WCHAR *)(info + 1), max_path_len, buffer, buffer_len, &current_path_len);
            if (len < sizeof(*info))
            {
                status = STATUS_INFO_LENGTH_MISMATCH;
            }

            if (ret_len) *ret_len = sizeof(*info) + current_path_len + sizeof(WCHAR);
            if (!status)
            {
                info->SectionFileName.Buffer = (WCHAR *)(info + 1);
                info->SectionFileName.Length = current_path_len;
                info->SectionFileName.MaximumLength = current_path_len + sizeof(WCHAR);
                info->SectionFileName.Buffer[current_path_len / sizeof(WCHAR)] = 0;
            }
        }
    }
    SERVER_END_REQ;
    free(buffer);
    return status;
}

static unsigned int get_memory_image_info( HANDLE process, LPCVOID addr, MEMORY_IMAGE_INFORMATION *info,
                                           SIZE_T len, SIZE_T *res_len )
{
    unsigned int status;

    if (len < sizeof(*info)) return STATUS_INFO_LENGTH_MISMATCH;
    memset( info, 0, sizeof(*info) );

    SERVER_START_REQ( get_image_view_info )
    {
        req->process = wine_server_obj_handle( process );
        req->addr = wine_server_client_ptr( addr );
        status = wine_server_call( req );
        if (!status && reply->base)
        {
            info->ImageBase = wine_server_get_ptr( reply->base );
            info->SizeOfImage = reply->size;
            info->ImageSigningLevel = 12;
        }
    }
    SERVER_END_REQ;

    if (status == STATUS_NOT_MAPPED_VIEW)
    {
        MEMORY_BASIC_INFORMATION basic_info;

        status = get_basic_memory_info( process, addr, &basic_info, sizeof(basic_info), NULL );
        if (status || basic_info.State == MEM_FREE) status = STATUS_INVALID_ADDRESS;
    }

    if (!status && res_len) *res_len = sizeof(*info);
    return status;
}


/***********************************************************************
 *             NtQueryVirtualMemory   (NTDLL.@)
 *             ZwQueryVirtualMemory   (NTDLL.@)
 */
NTSTATUS WINAPI NtQueryVirtualMemory( HANDLE process, LPCVOID addr,
                                      MEMORY_INFORMATION_CLASS info_class,
                                      PVOID buffer, SIZE_T len, SIZE_T *res_len )
{
    NTSTATUS status;

    TRACE("(%p, %p, info_class=%d, %p, %ld, %p)\n",
          process, addr, info_class, buffer, len, res_len);

    switch(info_class)
    {
        case MemoryBasicInformation:
            return get_basic_memory_info( process, addr, buffer, len, res_len );

        case MemoryWorkingSetExInformation:
            return get_working_set_ex( process, addr, buffer, len, res_len );

        case MemoryMappedFilenameInformation:
            return get_memory_section_name( process, addr, buffer, len, res_len );

        case MemoryRegionInformation:
            return get_memory_region_info( process, addr, buffer, len, res_len );

        case MemoryImageInformation:
            return get_memory_image_info( process, addr, buffer, len, res_len );

        case MemoryWineLoadUnixLib:
        case MemoryWineLoadUnixLibWow64:
            if (len != sizeof(unixlib_handle_t)) return STATUS_INFO_LENGTH_MISMATCH;
            if (process == GetCurrentProcess())
            {
                void *module = (void *)addr;
                const void *funcs = NULL;

                status = load_builtin_unixlib( module, info_class == MemoryWineLoadUnixLibWow64, &funcs );
                if (!status) *(unixlib_handle_t *)buffer = (UINT_PTR)funcs;
                return status;
            }
            return STATUS_INVALID_HANDLE;

        case MemoryWineLoadUnixLibByName:
        case MemoryWineLoadUnixLibByNameWow64:
            if (process == GetCurrentProcess())
            {
                UINT64 res[2];
                const UNICODE_STRING *name = addr;
                NTSTATUS (*entry)(void) = NULL;
                const void *funcs;
                void *handle;

                if ((status = load_unixlib_by_name( name, &handle ))) return status;
                res[0] = (UINT_PTR)handle;
                if (!(status = get_unixlib_funcs( handle, info_class == MemoryWineLoadUnixLibByNameWow64,
                                                  &funcs, &entry )))
                {
                    res[1] = (UINT_PTR)funcs;
                    if (entry) status = entry();
                }
                if (status) dlclose( handle );
                else memcpy( buffer, res, min( len, sizeof(res) ));
                return status;
            }
            return STATUS_INVALID_HANDLE;

        case MemoryWineUnloadUnixLib:
            if (process == GetCurrentProcess())
            {
                const unixlib_module_t *handle = addr;

                if (!dlclose( (void *)(UINT_PTR)*handle )) return STATUS_SUCCESS;
            }
            return STATUS_INVALID_HANDLE;

        default:
            FIXME("(%p,%p,info_class=%d,%p,%ld,%p) Unknown information class\n",
                  process, addr, info_class, buffer, len, res_len);
            return STATUS_INVALID_INFO_CLASS;
    }
}


/***********************************************************************
 *             NtLockVirtualMemory   (NTDLL.@)
 *             ZwLockVirtualMemory   (NTDLL.@)
 */
NTSTATUS WINAPI NtLockVirtualMemory( HANDLE process, PVOID *addr, SIZE_T *size, ULONG unknown )
{
    unsigned int status = STATUS_SUCCESS;

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        memset( &call, 0, sizeof(call) );

        call.virtual_lock.type = APC_VIRTUAL_LOCK;
        call.virtual_lock.addr = wine_server_client_ptr( *addr );
        call.virtual_lock.size = *size;
        status = server_queue_process_apc( process, &call, &result );
        if (status != STATUS_SUCCESS) return status;

        if (result.virtual_lock.status == STATUS_SUCCESS)
        {
            *addr = wine_server_get_ptr( result.virtual_lock.addr );
            *size = result.virtual_lock.size;
        }
        return result.virtual_lock.status;
    }

    *size = ROUND_SIZE( *addr, *size, page_mask );
    *addr = ROUND_ADDR( *addr, page_mask );

    if (mlock( ROUND_ADDR( *addr, host_page_mask ), ROUND_SIZE( *addr, *size, host_page_mask ) ))
        status = STATUS_ACCESS_DENIED;
    return status;
}


/***********************************************************************
 *             NtUnlockVirtualMemory   (NTDLL.@)
 *             ZwUnlockVirtualMemory   (NTDLL.@)
 */
NTSTATUS WINAPI NtUnlockVirtualMemory( HANDLE process, PVOID *addr, SIZE_T *size, ULONG unknown )
{
    unsigned int status = STATUS_SUCCESS;

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        memset( &call, 0, sizeof(call) );

        call.virtual_unlock.type = APC_VIRTUAL_UNLOCK;
        call.virtual_unlock.addr = wine_server_client_ptr( *addr );
        call.virtual_unlock.size = *size;
        status = server_queue_process_apc( process, &call, &result );
        if (status != STATUS_SUCCESS) return status;

        if (result.virtual_unlock.status == STATUS_SUCCESS)
        {
            *addr = wine_server_get_ptr( result.virtual_unlock.addr );
            *size = result.virtual_unlock.size;
        }
        return result.virtual_unlock.status;
    }

    *size = ROUND_SIZE( *addr, *size, page_mask );
    *addr = ROUND_ADDR( *addr, page_mask );

    if (munlock( ROUND_ADDR( *addr, host_page_mask ), ROUND_SIZE( *addr, *size, host_page_mask ) ))
        status = STATUS_ACCESS_DENIED;
    return status;
}


/***********************************************************************
 *             NtMapViewOfSection   (NTDLL.@)
 *             ZwMapViewOfSection   (NTDLL.@)
 */
NTSTATUS WINAPI NtMapViewOfSection( HANDLE handle, HANDLE process, PVOID *addr_ptr, ULONG_PTR zero_bits,
                                    SIZE_T commit_size, const LARGE_INTEGER *offset_ptr, SIZE_T *size_ptr,
                                    SECTION_INHERIT inherit, ULONG alloc_type, ULONG protect )
{
    unsigned int res;
    SIZE_T mask = granularity_mask;
    LARGE_INTEGER offset;

    offset.QuadPart = offset_ptr ? offset_ptr->QuadPart : 0;

    TRACE("handle=%p process=%p addr=%p off=%s size=0x%lx alloc_type=0x%x access=0x%x\n",
          handle, process, *addr_ptr, wine_dbgstr_longlong(offset.QuadPart), *size_ptr, alloc_type, protect );

    /* Check parameters */
    if (zero_bits > 21 && zero_bits < 32)
        return STATUS_INVALID_PARAMETER_4;

    /* If both addr_ptr and zero_bits are passed, they have match */
    if (zero_bits && zero_bits < 32 && ((UINT_PTR)*addr_ptr >> (32 - zero_bits)))
        return STATUS_INVALID_PARAMETER_4;
    if (zero_bits >= 32 && ((UINT_PTR)*addr_ptr & ~zero_bits))
        return STATUS_INVALID_PARAMETER_4;

    if (!is_win64 && !is_wow64())
    {
        if (zero_bits >= 32) return STATUS_INVALID_PARAMETER_4;
        if (alloc_type & AT_ROUND_TO_PAGE)
        {
            *addr_ptr = ROUND_ADDR( *addr_ptr, page_mask );
            mask = page_mask;
        }
    }
    else if (alloc_type & AT_ROUND_TO_PAGE) return STATUS_INVALID_PARAMETER_9;

    if (alloc_type & MEM_REPLACE_PLACEHOLDER) mask = page_mask;
    if (offset.u.LowPart & mask) return STATUS_MAPPED_ALIGNMENT;
    if ((UINT_PTR)*addr_ptr & mask) return STATUS_MAPPED_ALIGNMENT;
    if ((UINT_PTR)*addr_ptr & host_page_mask)
    {
        ERR( "unaligned placeholder at %p\n", *addr_ptr );
        return STATUS_MAPPED_ALIGNMENT;
    }

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        if (is_old_wow64() && !zero_bits) zero_bits = ~0u;

        memset( &call, 0, sizeof(call) );

        call.map_view.type         = APC_MAP_VIEW;
        call.map_view.handle       = wine_server_obj_handle( handle );
        call.map_view.addr         = wine_server_client_ptr( *addr_ptr );
        call.map_view.size         = *size_ptr;
        call.map_view.offset       = offset.QuadPart;
        call.map_view.zero_bits    = zero_bits;
        call.map_view.alloc_type   = alloc_type;
        call.map_view.prot         = protect;
        res = server_queue_process_apc( process, &call, &result );
        if (res != STATUS_SUCCESS) return res;

        if (NT_SUCCESS(result.map_view.status))
        {
            *addr_ptr = wine_server_get_ptr( result.map_view.addr );
            *size_ptr = result.map_view.size;
        }
        return result.map_view.status;
    }

    return virtual_map_section( handle, addr_ptr, 0, get_zero_bits_limit( zero_bits ), commit_size,
                                offset_ptr, size_ptr, alloc_type, protect, 0 );
}

/***********************************************************************
 *             NtMapViewOfSectionEx   (NTDLL.@)
 *             ZwMapViewOfSectionEx   (NTDLL.@)
 */
NTSTATUS WINAPI NtMapViewOfSectionEx( HANDLE handle, HANDLE process, PVOID *addr_ptr,
                                      const LARGE_INTEGER *offset_ptr, SIZE_T *size_ptr,
                                      ULONG alloc_type, ULONG protect,
                                      MEM_EXTENDED_PARAMETER *parameters, ULONG count )
{
    ULONG_PTR limit_low = 0, limit_high = 0, align = 0;
    ULONG attributes = 0;
    USHORT machine = 0;
    unsigned int status;
    SIZE_T mask = granularity_mask;
    LARGE_INTEGER offset;

    offset.QuadPart = offset_ptr ? offset_ptr->QuadPart : 0;

    TRACE( "handle=%p process=%p addr=%p off=%s size=0x%lx alloc_type=0x%x access=0x%x\n",
           handle, process, *addr_ptr, wine_dbgstr_longlong(offset.QuadPart), *size_ptr, alloc_type, protect );

    status = get_extended_params( parameters, count, &limit_low, &limit_high,
                                  &align, &attributes, &machine );
    if (status) return status;

    if (align) return STATUS_INVALID_PARAMETER;
    if (*addr_ptr && (limit_low || limit_high)) return STATUS_INVALID_PARAMETER;

    if (alloc_type & AT_ROUND_TO_PAGE)
    {
        if (is_win64 || is_wow64()) return STATUS_INVALID_PARAMETER;
        *addr_ptr = ROUND_ADDR( *addr_ptr, page_mask );
        mask = page_mask;
    }

    if (alloc_type & MEM_REPLACE_PLACEHOLDER) mask = page_mask;
    if (offset.u.LowPart & mask) return STATUS_MAPPED_ALIGNMENT;
    if ((UINT_PTR)*addr_ptr & mask) return STATUS_MAPPED_ALIGNMENT;
    if ((UINT_PTR)*addr_ptr & host_page_mask)
    {
        ERR( "unaligned placeholder at %p\n", *addr_ptr );
        return STATUS_MAPPED_ALIGNMENT;
    }

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        if (is_old_wow64() && !limit_high && !*addr_ptr) limit_high = ~0u;

        memset( &call, 0, sizeof(call) );

        call.map_view_ex.type         = APC_MAP_VIEW_EX;
        call.map_view_ex.handle       = wine_server_obj_handle( handle );
        call.map_view_ex.addr         = wine_server_client_ptr( *addr_ptr );
        call.map_view_ex.size         = *size_ptr;
        call.map_view_ex.offset       = offset.QuadPart;
        call.map_view_ex.limit_low    = limit_low;
        call.map_view_ex.limit_high   = limit_high;
        call.map_view_ex.alloc_type   = alloc_type;
        call.map_view_ex.prot         = protect;
        call.map_view_ex.machine      = machine;
        status = server_queue_process_apc( process, &call, &result );
        if (status != STATUS_SUCCESS) return status;

        if (NT_SUCCESS(result.map_view_ex.status))
        {
            *addr_ptr = wine_server_get_ptr( result.map_view_ex.addr );
            *size_ptr = result.map_view_ex.size;
        }
        return result.map_view_ex.status;
    }

    return virtual_map_section( handle, addr_ptr, limit_low, limit_high, 0,
                                offset_ptr, size_ptr, alloc_type, protect, machine );
}


/***********************************************************************
 *             unmap_view_of_section
 *
 * NtUnmapViewOfSection[Ex] implementation.
 */
static NTSTATUS unmap_view_of_section( HANDLE process, PVOID addr, ULONG flags )
{
    struct file_view *view;
    unsigned int status = STATUS_NOT_MAPPED_VIEW;
    sigset_t sigset;

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        memset( &call, 0, sizeof(call) );

        call.unmap_view.type = APC_UNMAP_VIEW;
        call.unmap_view.addr = wine_server_client_ptr( addr );
        call.unmap_view.flags = flags;
        status = server_queue_process_apc( process, &call, &result );
        if (status == STATUS_SUCCESS) status = result.unmap_view.status;
        return status;
    }

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!(view = find_view( addr, 0 )) || is_view_valloc( view )) goto done;

    if (flags & MEM_PRESERVE_PLACEHOLDER && !(view->protect & VPROT_PLACEHOLDER))
    {
        status = STATUS_CONFLICTING_ADDRESSES;
        goto done;
    }
    if (view->protect & VPROT_SYSTEM)
    {
        struct builtin_module *builtin = get_builtin_module( view->base );

        if (builtin && builtin->refcount > 1)
        {
            TRACE( "not freeing in-use builtin %p\n", view->base );
            builtin->refcount--;
            server_leave_uninterrupted_section( &virtual_mutex, &sigset );
            return STATUS_SUCCESS;
        }
    }

    SERVER_START_REQ( unmap_view )
    {
        req->base = wine_server_client_ptr( view->base );
        status = wine_server_call( req );
    }
    SERVER_END_REQ;
    if (!status)
    {
        if (view->protect & SEC_IMAGE) release_builtin_module( view->base );
        if (flags & MEM_PRESERVE_PLACEHOLDER) free_pages_preserve_placeholder( view, view->base, view->size );
        else delete_view( view );
    }
    else FIXME( "failed to unmap %p %x\n", view->base, status );
done:
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}


/***********************************************************************
 *             NtUnmapViewOfSection   (NTDLL.@)
 *             ZwUnmapViewOfSection   (NTDLL.@)
 */
NTSTATUS WINAPI NtUnmapViewOfSection( HANDLE process, PVOID addr )
{
    return unmap_view_of_section( process, addr, 0 );
}

/***********************************************************************
 *             NtUnmapViewOfSectionEx   (NTDLL.@)
 *             ZwUnmapViewOfSectionEx   (NTDLL.@)
 */
NTSTATUS WINAPI NtUnmapViewOfSectionEx( HANDLE process, PVOID addr, ULONG flags )
{
    static const ULONG type_mask = MEM_UNMAP_WITH_TRANSIENT_BOOST | MEM_PRESERVE_PLACEHOLDER;

    if (flags & ~type_mask)
    {
        WARN( "Unsupported flags %#x.\n", flags );
        return STATUS_INVALID_PARAMETER;
    }
    if (flags & MEM_UNMAP_WITH_TRANSIENT_BOOST) FIXME( "Ignoring MEM_UNMAP_WITH_TRANSIENT_BOOST.\n" );
    return unmap_view_of_section( process, addr, flags );
}

/******************************************************************************
 *             virtual_fill_image_information
 *
 * Helper for NtQuerySection.
 */
void virtual_fill_image_information( const struct pe_image_info *pe_info, SECTION_IMAGE_INFORMATION *info )
{
    info->TransferAddress             = wine_server_get_ptr( pe_info->base + pe_info->entry_point );
    info->ZeroBits                    = pe_info->zerobits;
    info->MaximumStackSize            = pe_info->stack_size;
    info->CommittedStackSize          = pe_info->stack_commit;
    info->SubSystemType               = pe_info->subsystem;
    info->MinorSubsystemVersion       = pe_info->subsystem_minor;
    info->MajorSubsystemVersion       = pe_info->subsystem_major;
    info->MajorOperatingSystemVersion = pe_info->osversion_major;
    info->MinorOperatingSystemVersion = pe_info->osversion_minor;
    info->ImageCharacteristics        = pe_info->image_charact;
    info->DllCharacteristics          = pe_info->dll_charact;
    info->Machine                     = pe_info->machine;
    info->ImageContainsCode           = pe_info->contains_code;
    info->ImageFlags                  = pe_info->image_flags;
    info->LoaderFlags                 = pe_info->loader_flags;
    info->ImageFileSize               = pe_info->file_size;
    info->CheckSum                    = pe_info->checksum;
#ifndef _WIN64 /* don't return 64-bit values to 32-bit processes */
    if (is_machine_64bit( pe_info->machine ))
    {
        info->TransferAddress = (void *)0x81231234;  /* sic */
        info->MaximumStackSize = 0x100000;
        info->CommittedStackSize = 0x10000;
    }
#endif
}

/******************************************************************************
 *             NtQuerySection   (NTDLL.@)
 *             ZwQuerySection   (NTDLL.@)
 */
NTSTATUS WINAPI NtQuerySection( HANDLE handle, SECTION_INFORMATION_CLASS class, void *ptr,
                                SIZE_T size, SIZE_T *ret_size )
{
    unsigned int status;
    struct pe_image_info image_info;

    switch (class)
    {
    case SectionBasicInformation:
        if (size < sizeof(SECTION_BASIC_INFORMATION)) return STATUS_INFO_LENGTH_MISMATCH;
        break;
    case SectionImageInformation:
        if (size < sizeof(SECTION_IMAGE_INFORMATION)) return STATUS_INFO_LENGTH_MISMATCH;
        break;
    default:
	FIXME( "class %u not implemented\n", class );
	return STATUS_NOT_IMPLEMENTED;
    }
    if (!ptr) return STATUS_ACCESS_VIOLATION;

    SERVER_START_REQ( get_mapping_info )
    {
        req->handle = wine_server_obj_handle( handle );
        req->access = SECTION_QUERY;
        wine_server_set_reply( req, &image_info, sizeof(image_info) );
        if (!(status = wine_server_call( req )))
        {
            if (class == SectionBasicInformation)
            {
                SECTION_BASIC_INFORMATION *info = ptr;
                info->Attributes    = reply->flags;
                info->BaseAddress   = NULL;
                info->Size.QuadPart = reply->size;
                if (ret_size) *ret_size = sizeof(*info);
            }
            else if (reply->flags & SEC_IMAGE)
            {
                SECTION_IMAGE_INFORMATION *info = ptr;
                virtual_fill_image_information( &image_info, info );
                if (ret_size) *ret_size = sizeof(*info);
            }
            else status = STATUS_SECTION_NOT_IMAGE;
        }
    }
    SERVER_END_REQ;

    return status;
}


/***********************************************************************
 *             NtFlushVirtualMemory   (NTDLL.@)
 *             ZwFlushVirtualMemory   (NTDLL.@)
 */
NTSTATUS WINAPI NtFlushVirtualMemory( HANDLE process, LPCVOID *addr_ptr,
                                      SIZE_T *size_ptr, IO_STATUS_BLOCK *io )
{
    struct file_view *view;
    unsigned int status = STATUS_SUCCESS;
    sigset_t sigset;
    void *addr = ROUND_ADDR( *addr_ptr, page_mask );

    if (io)
        FIXME("Currently output io values not set.\n");

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        memset( &call, 0, sizeof(call) );

        call.virtual_flush.type = APC_VIRTUAL_FLUSH;
        call.virtual_flush.addr = wine_server_client_ptr( addr );
        call.virtual_flush.size = *size_ptr;
        status = server_queue_process_apc( process, &call, &result );
        if (status != STATUS_SUCCESS) return status;

        if (result.virtual_flush.status == STATUS_SUCCESS)
        {
            *addr_ptr = wine_server_get_ptr( result.virtual_flush.addr );
            *size_ptr = result.virtual_flush.size;
        }
        return result.virtual_flush.status;
    }

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!(view = find_view( addr, *size_ptr ))) status = STATUS_INVALID_PARAMETER;
    else
    {
        if (!*size_ptr) *size_ptr = view->size;
        *addr_ptr = addr;
#ifdef MS_ASYNC
        if (msync( ROUND_ADDR( addr, host_page_mask ), ROUND_SIZE( addr, *size_ptr, host_page_mask ), MS_ASYNC ))
            status = STATUS_NOT_MAPPED_DATA;
#endif
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}


/***********************************************************************
 *             NtGetWriteWatch   (NTDLL.@)
 *             ZwGetWriteWatch   (NTDLL.@)
 */
NTSTATUS WINAPI NtGetWriteWatch( HANDLE process, ULONG flags, PVOID base, SIZE_T size, PVOID *addresses,
                                 ULONG_PTR *count, ULONG *granularity )
{
    NTSTATUS status = STATUS_SUCCESS;
    sigset_t sigset;

    size = ROUND_SIZE( base, size, page_mask );
    base = ROUND_ADDR( base, page_mask );

    if (!count || !granularity) return STATUS_ACCESS_VIOLATION;
    if (!*count || !size) return STATUS_INVALID_PARAMETER;
    if (flags & ~WRITE_WATCH_FLAG_RESET) return STATUS_INVALID_PARAMETER;

    if (!addresses) return STATUS_ACCESS_VIOLATION;

    TRACE( "%p %x %p-%p %p %lu\n", process, flags, base, (char *)base + size,
           addresses, *count );

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    if (is_write_watch_range( base, size ))
    {
        ULONG_PTR pos = 0;
        char *addr = base;
        char *end = addr + size;

        if (use_kernel_writewatch)
        {
            status = kernel_get_write_watches( base, size, addresses, count, flags & WRITE_WATCH_FLAG_RESET );
            if (flags & WRITE_WATCH_FLAG_RESET)
                phys_note_watch_results_locked( base, size, addresses, *count, status != STATUS_SUCCESS );
        }
        else
        {
            while (pos < *count && addr < end)
            {
                BYTE vprot = get_page_vprot( addr );
                if (vprot && !(vprot & VPROT_WRITEWATCH)) addresses[pos++] = addr;
                addr += page_size;
            }
            size = addr - (char *)base;
            *count = pos;
        }
        if (flags & WRITE_WATCH_FLAG_RESET && (enable_write_exceptions || !use_kernel_writewatch))
        {
            if (use_kernel_writewatch)
                set_page_vprot_exec_write_protect( base, size );
            else
                set_page_vprot_bits( base, size, VPROT_WRITEWATCH, 0 );
            mprotect_range( base, size, 0, 0 );
        }
        *granularity = page_size;
    }
    else status = STATUS_INVALID_PARAMETER;

    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}


/***********************************************************************
 *             NtResetWriteWatch   (NTDLL.@)
 *             ZwResetWriteWatch   (NTDLL.@)
 */
NTSTATUS WINAPI NtResetWriteWatch( HANDLE process, PVOID base, SIZE_T size )
{
    NTSTATUS status = STATUS_SUCCESS;
    sigset_t sigset;

    size = ROUND_SIZE( base, size, page_mask );
    base = ROUND_ADDR( base, page_mask );

    TRACE( "%p %p-%p\n", process, base, (char *)base + size );

    if (!size) return STATUS_INVALID_PARAMETER;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    if (is_write_watch_range( base, size ))
        reset_write_watches( base, size );
    else
        status = STATUS_INVALID_PARAMETER;

    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}


/***********************************************************************
 *             NtReadVirtualMemory   (NTDLL.@)
 *             ZwReadVirtualMemory   (NTDLL.@)
 */
NTSTATUS WINAPI NtReadVirtualMemory( HANDLE process, const void *addr, void *buffer,
                                     SIZE_T size, SIZE_T *bytes_read )
{
    unsigned int status;

    if (!virtual_check_buffer_for_write( buffer, size ))
    {
        status = STATUS_ACCESS_VIOLATION;
        size = 0;
    }
    else if (process == GetCurrentProcess())
    {
        __TRY
        {
            memmove( buffer, addr, size );
            status = STATUS_SUCCESS;
        }
        __EXCEPT
        {
            status = STATUS_PARTIAL_COPY;
            size = 0;
        }
        __ENDTRY
    }
    else
    {
        SERVER_START_REQ( read_process_memory )
        {
            req->handle = wine_server_obj_handle( process );
            req->addr   = wine_server_client_ptr( addr );
            wine_server_set_reply( req, buffer, size );
            if ((status = wine_server_call( req ))) size = 0;
        }
        SERVER_END_REQ;
    }
    if (bytes_read) *bytes_read = size;
    return status;
}


/***********************************************************************
 *             NtWriteVirtualMemory   (NTDLL.@)
 *             ZwWriteVirtualMemory   (NTDLL.@)
 */
NTSTATUS WINAPI NtWriteVirtualMemory( HANDLE process, void *addr, const void *buffer,
                                      SIZE_T size, SIZE_T *bytes_written )
{
    unsigned int status;

    if (virtual_check_buffer_for_read( buffer, size ))
    {
        SERVER_START_REQ( write_process_memory )
        {
            req->handle     = wine_server_obj_handle( process );
            req->addr       = wine_server_client_ptr( addr );
            wine_server_add_data( req, buffer, size );
            status = wine_server_call( req );
            size = reply->written;
        }
        SERVER_END_REQ;
    }
    else
    {
        status = STATUS_PARTIAL_COPY;
        size = 0;
    }
    if (bytes_written) *bytes_written = size;
    return status;
}


/***********************************************************************
 *             NtAreMappedFilesTheSame   (NTDLL.@)
 *             ZwAreMappedFilesTheSame   (NTDLL.@)
 */
NTSTATUS WINAPI NtAreMappedFilesTheSame(PVOID addr1, PVOID addr2)
{
    struct file_view *view1, *view2;
    unsigned int status;
    sigset_t sigset;

    TRACE("%p %p\n", addr1, addr2);

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );

    view1 = find_view( addr1, 0 );
    view2 = find_view( addr2, 0 );

    if (!view1 || !view2)
        status = STATUS_INVALID_ADDRESS;
    else if (is_view_valloc( view1 ) || is_view_valloc( view2 ))
        status = STATUS_CONFLICTING_ADDRESSES;
    else if (view1 == view2)
        status = STATUS_SUCCESS;
    else if ((view1->protect & VPROT_SYSTEM) || (view2->protect & VPROT_SYSTEM))
        status = STATUS_NOT_SAME_DEVICE;
    else
    {
        SERVER_START_REQ( is_same_mapping )
        {
            req->base1 = wine_server_client_ptr( view1->base );
            req->base2 = wine_server_client_ptr( view2->base );
            status = wine_server_call( req );
        }
        SERVER_END_REQ;
    }

    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}


static NTSTATUS prefetch_memory( HANDLE process, ULONG_PTR count,
                                 PMEMORY_RANGE_ENTRY addresses, ULONG flags )
{
    ULONG_PTR i;
    PVOID base;
    SIZE_T size;
    static unsigned int once;

    if (!once++)
    {
        FIXME( "(process=%p,flags=%u) NtSetInformationVirtualMemory(VmPrefetchInformation) partial stub\n",
                process, flags );
    }

    for (i = 0; i < count; i++)
    {
        if (!addresses[i].NumberOfBytes) return STATUS_INVALID_PARAMETER_4;
    }

    if (process != NtCurrentProcess()) return STATUS_SUCCESS;

    for (i = 0; i < count; i++)
    {
        base = ROUND_ADDR( addresses[i].VirtualAddress, host_page_mask );
        size = ROUND_SIZE( addresses[i].VirtualAddress, addresses[i].NumberOfBytes, host_page_mask );
        madvise( base, size, MADV_WILLNEED );
    }

    return STATUS_SUCCESS;
}

static NTSTATUS set_dirty_state_information( ULONG_PTR count, MEMORY_RANGE_ENTRY *addresses )
{
    ULONG_PTR i;
    sigset_t sigset;
    NTSTATUS ret = STATUS_SUCCESS;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    for (i = 0; i < count; i++)
    {
        void *base = ROUND_ADDR( addresses[i].VirtualAddress, page_mask );
        SIZE_T size = ROUND_SIZE( addresses[i].VirtualAddress, addresses[i].NumberOfBytes, page_mask );
        struct file_view *view = find_view( base, size );

        if (!view)
        {
            ret = STATUS_MEMORY_NOT_ALLOCATED;
            break;
        }
        if (use_kernel_writewatch) reset_write_watches( base, size );
        else if (set_page_vprot_exec_write_protect( base, size ))
            mprotect_range( base, size, 0, 0 );
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return ret;
}

/***********************************************************************
 *           NtSetInformationVirtualMemory   (NTDLL.@)
 *           ZwSetInformationVirtualMemory   (NTDLL.@)
 */
NTSTATUS WINAPI NtSetInformationVirtualMemory( HANDLE process,
                                               VIRTUAL_MEMORY_INFORMATION_CLASS info_class,
                                               ULONG_PTR count, PMEMORY_RANGE_ENTRY addresses,
                                               PVOID ptr, ULONG size )
{
    TRACE("(%p, info_class=%d, %lu, %p, %p, %u)\n",
          process, info_class, count, addresses, ptr, size);

    switch (info_class)
    {
    case VmPrefetchInformation:
        if (!ptr) return STATUS_INVALID_PARAMETER_5;
        if (size != sizeof(ULONG)) return STATUS_INVALID_PARAMETER_6;
        if (!count) return STATUS_INVALID_PARAMETER_3;
        return prefetch_memory( process, count, addresses, *(ULONG *)ptr );

    case VmPageDirtyStateInformation:
        if (process != GetCurrentProcess()) return STATUS_NOT_SUPPORTED;
        if (!enable_write_exceptions) return STATUS_NOT_SUPPORTED;
        if (!ptr) return STATUS_INVALID_PARAMETER_5;
        if (size != sizeof(ULONG)) return STATUS_INVALID_PARAMETER_6;
        if (*(ULONG *)ptr) return STATUS_INVALID_PARAMETER_5;
        if (!count) return STATUS_INVALID_PARAMETER_3;
        return set_dirty_state_information( count, addresses );

    default:
        FIXME("(%p,info_class=%d,%lu,%p,%p,%u) Unknown information class\n",
              process, info_class, count, addresses, ptr, size);
        return STATUS_INVALID_PARAMETER_2;
    }
}


/**********************************************************************
 *           NtFlushInstructionCache  (NTDLL.@)
 */
NTSTATUS WINAPI NtFlushInstructionCache( HANDLE handle, const void *addr, SIZE_T size )
{
#if defined(__x86_64__) || defined(__i386__)
    /* no-op */
#elif defined(HAVE___CLEAR_CACHE)
    if (handle == GetCurrentProcess())
    {
        __clear_cache( (char *)addr, (char *)addr + size );
    }
    else
    {
        static int once;
        if (!once++) FIXME( "%p %p %ld other process not supported\n", handle, addr, size );
    }
#else
    static int once;
    if (!once++) FIXME( "%p %p %ld\n", handle, addr, size );
#endif
    return STATUS_SUCCESS;
}


#ifdef __APPLE__

/**********************************************************************
 *           NtFlushProcessWriteBuffers  (NTDLL.@)
 */
NTSTATUS WINAPI NtFlushProcessWriteBuffers(void)
{
    /* Taken from https://github.com/dotnet/runtime/blob/7be37908e5a1cbb83b1062768c1649827eeaceaa/src/coreclr/pal/src/thread/process.cpp#L2799 */
    mach_msg_type_number_t count, i;
    thread_act_array_t threads;

    /* Get references to all threads of this process */
    if (task_threads( mach_task_self(), &threads, &count )) return STATUS_SUCCESS;

    for (i = 0; i < count; i++)
    {
        uintptr_t reg_values[128];
        size_t reg_count = ARRAY_SIZE( reg_values );
        uintptr_t sp;

        /* Request the thread's register pointer values to force the thread to go through a memory barrier */
        thread_get_register_pointer_values( threads[i], &sp, &reg_count, reg_values );
        mach_port_deallocate( mach_task_self(), threads[i] );
    }
    vm_deallocate( mach_task_self(), (vm_address_t)threads, count * sizeof(threads[0]) );
    return STATUS_SUCCESS;
}

#elif defined(__linux__) && defined(__NR_membarrier)

#define MEMBARRIER_CMD_PRIVATE_EXPEDITED            0x08
#define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED   0x10

static pthread_once_t membarrier_init_once = PTHREAD_ONCE_INIT;

static int membarrier( int cmd, unsigned int flags, int cpu_id )
{
    return syscall( __NR_membarrier, cmd, flags, cpu_id );
}

static void membarrier_init(void)
{
    if (membarrier( MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0 ))
        FIXME( "membarrier not supported for NtFlushProcessWriteBuffers\n" );
}

/**********************************************************************
 *           NtFlushProcessWriteBuffers  (NTDLL.@)
 */
NTSTATUS WINAPI NtFlushProcessWriteBuffers(void)
{
    pthread_once( &membarrier_init_once, membarrier_init );
    membarrier( MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0 );
    return STATUS_SUCCESS;
}

#else /* __linux__ */

/**********************************************************************
 *           NtFlushProcessWriteBuffers  (NTDLL.@)
 */
NTSTATUS WINAPI NtFlushProcessWriteBuffers(void)
{
    static int once = 0;
    if (!once++) FIXME( "stub\n" );
    return STATUS_SUCCESS;
}

#endif

/**********************************************************************
 *           NtCreatePagingFile  (NTDLL.@)
 */
NTSTATUS WINAPI NtCreatePagingFile( UNICODE_STRING *name, LARGE_INTEGER *min_size,
                                    LARGE_INTEGER *max_size, LARGE_INTEGER *actual_size )
{
    FIXME( "(%s %p %p %p) stub\n", debugstr_us(name), min_size, max_size, actual_size );
    return STATUS_SUCCESS;
}

#ifndef _WIN64

/***********************************************************************
 *             NtWow64AllocateVirtualMemory64   (NTDLL.@)
 *             ZwWow64AllocateVirtualMemory64   (NTDLL.@)
 */
NTSTATUS WINAPI NtWow64AllocateVirtualMemory64( HANDLE process, ULONG64 *ret, ULONG64 zero_bits,
                                                ULONG64 *size_ptr, ULONG type, ULONG protect )
{
    void *base;
    SIZE_T size;
    unsigned int status;

    TRACE("%p %s %s %x %08x\n", process,
          wine_dbgstr_longlong(*ret), wine_dbgstr_longlong(*size_ptr), type, protect );

    if (!*size_ptr) return STATUS_INVALID_PARAMETER_4;
    if (zero_bits > 21 && zero_bits < 32) return STATUS_INVALID_PARAMETER_3;

    if (process != NtCurrentProcess())
    {
        union apc_call call;
        union apc_result result;

        memset( &call, 0, sizeof(call) );

        call.virtual_alloc.type         = APC_VIRTUAL_ALLOC;
        call.virtual_alloc.addr         = *ret;
        call.virtual_alloc.size         = *size_ptr;
        call.virtual_alloc.zero_bits    = zero_bits;
        call.virtual_alloc.op_type      = type;
        call.virtual_alloc.prot         = protect;
        status = server_queue_process_apc( process, &call, &result );
        if (status != STATUS_SUCCESS) return status;

        if (result.virtual_alloc.status == STATUS_SUCCESS)
        {
            *ret      = result.virtual_alloc.addr;
            *size_ptr = result.virtual_alloc.size;
        }
        return result.virtual_alloc.status;
    }

    base = (void *)(ULONG_PTR)*ret;
    size = *size_ptr;
    if ((ULONG_PTR)base != *ret) return STATUS_CONFLICTING_ADDRESSES;
    if (size != *size_ptr) return STATUS_WORKING_SET_LIMIT_RANGE;

    status = NtAllocateVirtualMemory( process, &base, zero_bits, &size, type, protect );
    if (!status)
    {
        *ret = (ULONG_PTR)base;
        *size_ptr = size;
    }
    return status;
}


/***********************************************************************
 *             NtWow64ReadVirtualMemory64   (NTDLL.@)
 *             ZwWow64ReadVirtualMemory64   (NTDLL.@)
 */
NTSTATUS WINAPI NtWow64ReadVirtualMemory64( HANDLE process, ULONG64 addr, void *buffer,
                                            ULONG64 size, ULONG64 *bytes_read )
{
    unsigned int status;

    if (size > MAXLONG) size = MAXLONG;

    if (virtual_check_buffer_for_write( buffer, size ))
    {
        SERVER_START_REQ( read_process_memory )
        {
            req->handle = wine_server_obj_handle( process );
            req->addr   = addr;
            wine_server_set_reply( req, buffer, size );
            if ((status = wine_server_call( req ))) size = 0;
        }
        SERVER_END_REQ;
    }
    else
    {
        status = STATUS_ACCESS_VIOLATION;
        size = 0;
    }
    if (bytes_read) *bytes_read = size;
    return status;
}


/***********************************************************************
 *             NtWow64WriteVirtualMemory64   (NTDLL.@)
 *             ZwWow64WriteVirtualMemory64   (NTDLL.@)
 */
NTSTATUS WINAPI NtWow64WriteVirtualMemory64( HANDLE process, ULONG64 addr, const void *buffer,
                                             ULONG64 size, ULONG64 *bytes_written )
{
    unsigned int status;

    if (size > MAXLONG) size = MAXLONG;

    if (virtual_check_buffer_for_read( buffer, size ))
    {
        SERVER_START_REQ( write_process_memory )
        {
            req->handle     = wine_server_obj_handle( process );
            req->addr       = addr;
            wine_server_add_data( req, buffer, size );
            if ((status = wine_server_call( req ))) size = 0;
        }
        SERVER_END_REQ;
    }
    else
    {
        status = STATUS_PARTIAL_COPY;
        size = 0;
    }
    if (bytes_written) *bytes_written = size;
    return status;
}


/***********************************************************************
 *             NtWow64GetNativeSystemInformation   (NTDLL.@)
 *             ZwWow64GetNativeSystemInformation   (NTDLL.@)
 */
NTSTATUS WINAPI NtWow64GetNativeSystemInformation( SYSTEM_INFORMATION_CLASS class, void *info,
                                                   ULONG len, ULONG *retlen )
{
    NTSTATUS status;

    switch (class)
    {
    case SystemCpuInformation:
        status = NtQuerySystemInformation( class, info, len, retlen );
        if (!status && is_old_wow64())
        {
            SYSTEM_CPU_INFORMATION *cpu = info;

            if (cpu->ProcessorArchitecture == PROCESSOR_ARCHITECTURE_INTEL)
                cpu->ProcessorArchitecture = PROCESSOR_ARCHITECTURE_AMD64;
        }
        return status;
    case SystemBasicInformation:
    case SystemEmulationBasicInformation:
    case SystemEmulationProcessorInformation:
        return NtQuerySystemInformation( class, info, len, retlen );
    case SystemNativeBasicInformation:
        return NtQuerySystemInformation( SystemBasicInformation, info, len, retlen );
    default:
        if (is_old_wow64()) return STATUS_INVALID_INFO_CLASS;
        return NtQuerySystemInformation( class, info, len, retlen );
    }
}

/***********************************************************************
 *             NtWow64IsProcessorFeaturePresent   (NTDLL.@)
 *             ZwWow64IsProcessorFeaturePresent   (NTDLL.@)
 */
NTSTATUS WINAPI NtWow64IsProcessorFeaturePresent( UINT feature )
{
    return feature < PROCESSOR_FEATURE_MAX && user_shared_data->ProcessorFeatures[feature];
}

#endif  /* _WIN64 */


/***********************************************************************
 * GameOS / AWE user-physical memory backing pool
 */

#define GAMEOS_PHYS_PAGE_SIZE   0x10000u  /* 64 KiB physical frames on Scarlett */
#define GAMEOS_PHYS_MAX_PAGES   GAMEOS_PHYSICAL_MAX_FRAMES /* 16 GiB sparse backing */
#define GAMEOS_PHYS_BITMAP_LEN  (GAMEOS_PHYS_MAX_PAGES / 64u)
#define GAMEOS_VA_MAP_CAP       (1u << 21) /* 2M entries = 128 GiB VA->PFN map */
#define GAMEOS_MAPPING_HISTORY 4096u
#define GAMEOS_WRITE_HISTORY   4096u
#define GAMEOS_ALIAS_REGION_SHIFT 21u

struct phys_va_entry
{
    UINT64 key; /* (va >> page_shift), 0 = empty */
    UINT64 pfn; /* 4 KiB PFN unit */
    UINT64 next_alias; /* VA key, stable when the hash table compacts */
    UINT64 prev_alias;
    UINT32 valid_pages; /* a 64 KiB frame may be partially decommitted */
    BOOL observed; /* a concurrent fault may arrive after restoring write access */
};

struct phys_alias
{
    UINT64 cookie;
    UINT64 mapping_generation;
    UINT64 protection_generation;
    UINT_PTR address;
    SIZE_T size, count;
    char *base;
    BOOL mixed, has_holes, storage;
    struct gameos_physical_tile tiles[];
};

struct phys_alias_slot
{
    struct phys_alias *alias;
    UINT32 generation, next;
};

struct phys_frame_writes
{
    UINT64 pages[GAMEOS_PHYS_PAGE_SIZE / 4096];
};

struct phys_mapping_change
{
    UINT64 generation;
    UINT32 before, after;
    BOOL full_replacement;
};

static struct
{
    int       fd;
    BOOL      file_backed;
    char     *frame_view;
    SIZE_T    frame_size;
    ULONG_PTR total_pages;
    ULONG_PTR allocated_pages;
    ULONG_PTR next_hint;
    UINT64    bitmap[GAMEOS_PHYS_BITMAP_LEN];
    HANDLE    section_handles[16];
    ULONG     section_count;
    struct phys_va_entry *va_map;
    UINT64 alias_heads[GAMEOS_PHYS_MAX_PAGES];
    SIZE_T    va_map_count;
    BOOL      va_map_overflow;
    UINT64    mapping_generation;
    UINT64    alias_global_generation;
    UINT64    alias_regions[GAMEOS_PHYSICAL_ALIAS_REGIONS];
    UINT64    mapping_history_floor;
    UINT32    next_mapping_change;
    struct phys_mapping_change mapping_history[GAMEOS_MAPPING_HISTORY];
    struct phys_alias_slot *alias_slots;
    UINT32 alias_capacity, free_alias_slot;
    UINT32 pins[GAMEOS_PHYS_MAX_PAGES];
    UINT64 allocations[GAMEOS_PHYS_MAX_PAGES];
    UINT64 allocation_generation;
    struct phys_frame_writes *writes;
    UINT64 write_epoch;
    UINT64 observed_write_epoch;
    UINT64 last_frame_write[GAMEOS_PHYS_MAX_PAGES];
    UINT32 write_history[GAMEOS_WRITE_HISTORY];
} phys_pool = { .fd = -1, .mapping_generation = 1 };

/* Asynchronous GameOS batches drop virtual_mutex while the kernel collects
 * writes. A physical reader must see their published results before sampling. */
static UINT32 phys_watch_batches;

/* Keep transient writers out of the GPU reader counts and write history. */
static UINT32 phys_storage_pins[GAMEOS_PHYS_MAX_PAGES];

static BOOL phys_frame_pinned_locked( UINT32 frame )
{
    return phys_pool.pins[frame] || phys_storage_pins[frame];
}

static struct phys_alias *find_phys_alias_locked( UINT64 cookie, BOOL storage )
{
    struct phys_alias *alias;
    UINT32 index = cookie;

    if (!index || index >= phys_pool.alias_capacity) return NULL;
    if (phys_pool.alias_slots[index].generation != (cookie >> 32)) return NULL;
    alias = phys_pool.alias_slots[index].alias;
    return alias && alias->storage == storage ? alias : NULL;
}

static inline SIZE_T phys_va_hash( UINT64 key )
{
    key ^= key >> 27;
    key *= 0x94d049bb133111ebull;
    key ^= key >> 31;
    return (SIZE_T)(key & (GAMEOS_VA_MAP_CAP - 1u));
}

static struct phys_va_entry *phys_va_slot_locked( UINT64 key )
{
    SIZE_T i = phys_va_hash( key ), probes;
    for (probes = 0; probes < GAMEOS_VA_MAP_CAP; ++probes)
    {
        if (!phys_pool.va_map[i].key || phys_pool.va_map[i].key == key)
            return &phys_pool.va_map[i];
        i = (i + 1) & (GAMEOS_VA_MAP_CAP - 1);
    }
    return NULL;
}

/* Keep generation addresses stable across unmaps and frame reuse. A small
 * upload can straddle two frames. Invalidating to all ones and assigning
 * globally increasing generations on rearm ensures that changing either
 * frame invalidates even the larger of the two previous generations. */
static UINT64 mirror_generations[GAMEOS_PHYS_MAX_PAGES], mirror_serial;

static void mirror_invalidate_locked( UINT32 frame )
{
    if (__atomic_load_n( &mirror_generations[frame], __ATOMIC_RELAXED ))
        __atomic_store_n( &mirror_generations[frame], ~0ull, __ATOMIC_RELEASE );
}

static BOOL mirror_was_armed_locked( const void *addr )
{
    const struct phys_va_entry *entry;

    if (!mirrors_enabled || !phys_pool.va_map || !mirror_possible( (UINT_PTR)addr )) return FALSE;
    entry = phys_va_slot_locked( ((UINT_PTR)addr & ~65535ull) >> page_shift );
    return entry && entry->key && entry->observed;
}

static void mirror_invalidate_range_locked( UINT_PTR start, UINT_PTR end )
{
    UINT_PTR va;

    if (!mirrors_enabled || !phys_pool.va_map || end <= start) return;
    if (end - start > (256u << 20))
    {
        UINT32 frame;
        for (frame = 0; frame < GAMEOS_PHYS_MAX_PAGES; ++frame) mirror_invalidate_locked( frame );
        return;
    }
    for (va = start & ~65535ull; va < end; va += 65536)
    {
        const struct phys_va_entry *entry;
        if (mirror_possible( va ) && (entry = phys_va_slot_locked( va >> page_shift )) && entry->key)
            mirror_invalidate_locked( entry->pfn / 16 );
        if (end - va <= 65536) break;
    }
}

static void phys_note_frame_writes_locked( UINT32 frame, UINT32 pages, BOOL merge_pending )
{
    UINT64 epoch;

    if (mirrors_enabled) mirror_invalidate_locked( frame );
    if (!phys_pool.writes || !pages || !phys_pool.pins[frame]) return;
    /* No journal reader can have seen a frame epoch newer than the
     * last successful query. Add watch results to that pending event. */
    epoch = phys_pool.last_frame_write[frame];
    if (!merge_pending || epoch <= phys_pool.observed_write_epoch)
    {
        epoch = ++phys_pool.write_epoch;
        phys_pool.last_frame_write[frame] = epoch;
        phys_pool.write_history[epoch % GAMEOS_WRITE_HISTORY] = frame;
    }
    while (pages)
    {
        phys_pool.writes[frame].pages[__builtin_ctz( pages )] = epoch;
        pages &= pages - 1;
    }
}

static void phys_note_mapping_writes_locked( const struct phys_va_entry *entry, UINT32 pages, BOOL merge_pending )
{
    if (mirrors_enabled && entry->key) mirror_invalidate_locked( entry->pfn / 16 );
    if (phys_pool.writes && entry->key)
        phys_note_frame_writes_locked( entry->pfn / (phys_pool.frame_size / page_size),
                entry->valid_pages & pages, merge_pending );
}

static void phys_note_write_range_locked( const void *base, SIZE_T size )
{
    UINT_PTR start = (UINT_PTR)base, end = start + size, frame;
    SIZE_T frame_size = phys_pool.frame_size;
    struct file_view *view;

    if (!phys_pool.writes || end <= start) return;
    if ((view = find_view( base, size )) && !view->has_phys_frames) return;
    for (frame = start & ~(frame_size - 1); frame < end; frame += frame_size)
    {
        struct phys_va_entry *entry = phys_va_slot_locked( frame >> page_shift );
        unsigned int lo = (max( start, frame ) - frame) >> page_shift;
        unsigned int hi = (min( end - frame, frame_size ) + page_mask) >> page_shift;
        if (entry) phys_note_mapping_writes_locked( entry, (1u << hi) - (1u << lo), FALSE );
        if (end - frame <= frame_size) break;
    }
}

static void gameos_record_texture_event_locked( UINT64 start, UINT64 end, UINT32 kind );

static void phys_notify_other_aliases_locked( const struct phys_va_entry *source, UINT_PTR frame, UINT32 pages )
{
    UINT64 key;

    if (!phys_pool.va_map || !phys_pool.alias_heads || !source || !source->key) return;
    if (!source->prev_alias && !source->next_alias) return;
    key = phys_pool.alias_heads[source->pfn / (phys_pool.frame_size / page_size)];
    while (key)
    {
        struct phys_va_entry *entry = phys_va_slot_locked( key );
        UINT_PTR alias = (UINT_PTR)key << page_shift;
        unsigned int bits = pages & source->valid_pages & entry->valid_pages;
        while (alias != frame && bits)
        {
            unsigned int first = __builtin_ctz( bits ), n = __builtin_ctz( ~(bits >> first) );
            UINT_PTR begin = alias + first * page_size;
            SIZE_T len = n * page_size;
            gameos_record_texture_event_locked( (UINT64)begin, (UINT64)begin + len, GAMEOS_TEX_EVENT_STORAGE );
            bits &= ~(((1u << n) - 1) << first);
        }
        key = entry->next_alias;
    }
}

static void phys_note_watch_results_locked( const void *base, SIZE_T size,
        void *const *addresses, ULONG_PTR count, BOOL failed )
{
    struct file_view *view;
    ULONG_PTR i = 0;
    SIZE_T frame_size = phys_pool.frame_size;

    if ((!phys_pool.writes && !phys_pool.alias_heads) || (!failed && !count)) return;
    if (failed)
    {
        /* An error may follow a partial reset. Preserve all possible writes. */
        if (phys_pool.writes) phys_note_write_range_locked( base, size );
        return;
    }
    if ((view = find_view( base, size )) && !view->has_phys_frames) return;
    /* PAGEMAP_SCAN reports pages in address order. Publish all of the
     * changed pages from one alias frame with one lookup and epoch. */
    while (i < count)
    {
        UINT_PTR address = (UINT_PTR)addresses[i];
        UINT_PTR frame = address & ~(frame_size - 1);
        struct phys_va_entry *entry = phys_va_slot_locked( frame >> page_shift );
        UINT32 pages = 0;

        do
        {
            pages |= 1u << ((address - frame) >> page_shift);
            if (++i == count) break;
            address = (UINT_PTR)addresses[i];
        } while ((address & ~(frame_size - 1)) == frame);
        if (entry)
        {
            phys_note_mapping_writes_locked( entry, pages, TRUE );
            phys_notify_other_aliases_locked( entry, frame, pages );
        }
    }
}

static void phys_va_unlink_alias_locked( const struct phys_va_entry *entry )
{
    if (entry->prev_alias) phys_va_slot_locked( entry->prev_alias )->next_alias = entry->next_alias;
    else phys_pool.alias_heads[entry->pfn / (phys_pool.frame_size / page_size)] = entry->next_alias;
    if (entry->next_alias) phys_va_slot_locked( entry->next_alias )->prev_alias = entry->prev_alias;
}

static UINT32 phys_alias_region_slot( UINT64 region )
{
    return region % GAMEOS_PHYSICAL_ALIAS_REGIONS;
}

static void phys_note_mapping_change_locked( UINT_PTR address, UINT32 before, UINT32 after, BOOL full_replacement )
{
    struct phys_mapping_change *change;

    if (mirrors_enabled)
    {
        mirror_invalidate_locked( before );
        mirror_invalidate_locked( after );
    }
    ++phys_pool.mapping_generation;
    /* No alias can depend on changes before the first lease. */
    if (phys_pool.alias_capacity)
    {
        if (address)
        {
            UINT32 region = phys_alias_region_slot( address >> GAMEOS_ALIAS_REGION_SHIFT );

            phys_pool.alias_regions[region] = phys_pool.mapping_generation;
        }
        else phys_pool.alias_global_generation = phys_pool.mapping_generation;
    }
    /* A retained mapping query continuously leases each indexed frame. */
    if (!phys_pool.pins[before]) before = 0;
    if (after == before || !phys_pool.pins[after]) after = 0;
    if (!before && !after) return;
    change = &phys_pool.mapping_history[phys_pool.next_mapping_change++ % GAMEOS_MAPPING_HISTORY];
    phys_pool.mapping_history_floor = change->generation;
    *change = (struct phys_mapping_change){phys_pool.mapping_generation, before, after, full_replacement};
}

static void phys_va_map_set_locked( const void *va, ULONG_PTR pfn )
{
    UINT64 key = (ULONG_PTR)va >> page_shift, *head;
    UINT32 stride = phys_pool.frame_size / page_size, pages = (1u << stride) - 1;
    struct phys_va_entry *entry;
    if (!phys_pool.va_map || !key || !pfn) return;
    if (!(entry = phys_va_slot_locked( key )))
    {
        /* An alias missing from the index makes a complete census impossible. */
        phys_pool.va_map_overflow = TRUE;
        mirror_invalidate_range_locked( 0, ~(UINT_PTR)0 );
        phys_note_mapping_change_locked( 0, 0, 0, FALSE );
        return;
    }
    /* MAP_FIXED replaces the old PTE write-watch state even for the same PFN. */
    phys_note_mapping_writes_locked( entry, ~0u, FALSE );
    if (entry->key && entry->pfn == pfn && entry->valid_pages == pages) return;
    phys_note_mapping_change_locked( (UINT_PTR)va, entry->key ? entry->pfn / stride : 0, pfn / stride,
            entry->key && entry->valid_pages == pages );
    entry->valid_pages = pages;
    if (entry->key && entry->pfn == pfn) return;
    entry->observed = FALSE;
    if (entry->key) phys_va_unlink_alias_locked( entry );
    else ++phys_pool.va_map_count;
    head = &phys_pool.alias_heads[pfn / stride];
    entry->key = key;
    entry->pfn = pfn;
    entry->prev_alias = 0;
    entry->next_alias = *head;
    if (*head) phys_va_slot_locked( *head )->prev_alias = key;
    *head = key;
}

static void phys_va_map_del_locked( const void *va )
{
    UINT64 key = (UINT64)(ULONG_PTR)va >> page_shift;
    SIZE_T mask = GAMEOS_VA_MAP_CAP - 1u;
    SIZE_T i, hole, probes = 0;

    if (!phys_pool.va_map || !key) return;
    i = phys_va_hash( key );
    while (phys_pool.va_map[i].key != 0 && probes < GAMEOS_VA_MAP_CAP)
    {
        if (phys_pool.va_map[i].key == key)
        {
            phys_note_mapping_writes_locked( &phys_pool.va_map[i], ~0u, FALSE );
            phys_note_mapping_change_locked( (UINT_PTR)va,
                    phys_pool.va_map[i].pfn / (phys_pool.frame_size / page_size), 0, FALSE );
            phys_va_unlink_alias_locked( &phys_pool.va_map[i] );
            hole = i;
            i = (i + 1u) & mask;
            while (phys_pool.va_map[i].key != 0)
            {
                SIZE_T ideal = phys_va_hash( phys_pool.va_map[i].key );
                if (((hole - ideal) & mask) < ((i - ideal) & mask))
                {
                    phys_pool.va_map[hole] = phys_pool.va_map[i];
                    hole = i;
                }
                i = (i + 1u) & mask;
            }
            phys_pool.va_map[hole].key = 0;
            phys_pool.va_map[hole].pfn = 0;
            if (phys_pool.va_map_count) phys_pool.va_map_count--;
            return;
        }
        i = (i + 1u) & mask;
        probes++;
    }
}

static ULONG_PTR phys_va_map_get_locked( const void *va )
{
    UINT64 key = (UINT64)(ULONG_PTR)va >> page_shift;
    struct phys_va_entry *entry;

    if (!phys_pool.va_map || !key) return 0;
    entry = phys_va_slot_locked( key );
    return entry && entry->key && entry->valid_pages == (1u << (phys_pool.frame_size / page_size)) - 1
            ? entry->pfn : 0;
}

static UINT64 phys_frame_allocation_locked( UINT32 frame )
{
    if (!frame || frame >= phys_pool.total_pages || !(phys_pool.bitmap[frame / 64] & (1ull << (frame % 64))))
        return 0;
    return phys_pool.allocations[frame];
}

static BOOL phys_read_alias_tile_locked( const struct phys_alias *alias, UINT_PTR frame,
        struct gameos_physical_tile *tile, BOOL *has_holes )
{
    const UINT_PTR end = alias->address + alias->size;
    const struct phys_va_entry *entry = phys_va_slot_locked( frame >> page_shift );
    unsigned int lo = (max( frame, alias->address ) - frame) >> page_shift;
    unsigned int hi = (min( end - frame, phys_pool.frame_size ) + page_mask) >> page_shift;
    unsigned int mask = (1u << hi) - (1u << lo);
    unsigned int pages = entry && entry->key ? entry->valid_pages & mask : 0;
    unsigned int missing = mask & ~pages;

    if (missing)
    {
        if (!alias->mixed) return FALSE;
        *has_holes = TRUE;
        /* Only uncommitted pages can become sparse holes. */
        while (missing)
        {
            unsigned int page = __builtin_ctz( missing );
            if (get_page_vprot( (void *)(frame + page * page_size) ) & VPROT_COMMITTED) return FALSE;
            missing &= missing - 1;
        }
    }
    if (pages)
    {
        tile->frame = entry->pfn / (phys_pool.frame_size / page_size);
        tile->pages = entry->valid_pages;
        if (!(tile->allocation = phys_frame_allocation_locked( tile->frame ))) return FALSE;
    }
    return TRUE;
}

static BOOL phys_alias_can_skip_regions_locked( const struct phys_alias *alias )
{
    return !phys_pool.va_map_overflow && alias->mapping_generation >= phys_pool.alias_global_generation
            && (!alias->has_holes || alias->protection_generation == vprot_gen);
}

/* Return the count of frames left in a known unchanged region. Region hash
 * collisions can only cause extra checks. The caller holds virtual_mutex. */
static SIZE_T phys_alias_clean_frames_locked( const struct phys_alias *alias, UINT_PTR frame, SIZE_T remaining )
{
    const UINT_PTR mask = ((UINT_PTR)1 << GAMEOS_ALIAS_REGION_SHIFT) - 1;
    UINT32 slot = phys_alias_region_slot( frame >> GAMEOS_ALIAS_REGION_SHIFT );

    if (phys_pool.alias_regions[slot] > alias->mapping_generation) return 0;
    return min( remaining, ((mask + 1) - (frame & mask)) / phys_pool.frame_size );
}

static BOOL phys_alias_frames_locked( struct phys_alias *alias, BOOL check )
{
    SIZE_T frame_size = phys_pool.frame_size, i = 0;
    UINT_PTR first = alias->address & ~(frame_size - 1);
    BOOL has_holes = FALSE, skip_regions = check && phys_alias_can_skip_regions_locked( alias );

    while (i < alias->count)
    {
        UINT_PTR frame = first + i * frame_size;
        SIZE_T clean = skip_regions ? phys_alias_clean_frames_locked( alias, frame, alias->count - i ) : 0;
        struct gameos_physical_tile tile = {0};

        if (clean)
        {
            i += clean;
            continue;
        }
        if (!phys_read_alias_tile_locked( alias, frame, &tile, &has_holes )) return FALSE;
        if (check)
        {
            if (alias->tiles[i].frame != tile.frame || alias->tiles[i].allocation != tile.allocation
                    || (alias->mixed && alias->tiles[i].pages != tile.pages)) return FALSE;
        }
        else alias->tiles[i] = tile;
        ++i;
    }
    if (!check || !skip_regions) alias->has_holes = has_holes;
    return TRUE;
}

static void phys_index_alias_locked( struct gameos_physical_alias_index *index, const struct phys_alias *alias )
{
    UINT64 region = alias->address >> GAMEOS_ALIAS_REGION_SHIFT;
    UINT64 last = (alias->address + alias->size - 1) >> GAMEOS_ALIAS_REGION_SHIFT;

    if (last - region >= GAMEOS_PHYSICAL_ALIAS_REGIONS)
    {
        memset( index->regions, 0xff, sizeof(index->regions) );
        return;
    }
    for (; region <= last; ++region)
    {
        UINT32 slot = phys_alias_region_slot( region );

        index->regions[slot / 64] |= 1ull << (slot % 64);
    }
}

static BOOL phys_alias_mappings_unchanged_locked( const struct phys_alias *alias )
{
    UINT64 region = alias->address >> GAMEOS_ALIAS_REGION_SHIFT;
    UINT64 last = (alias->address + alias->size - 1) >> GAMEOS_ALIAS_REGION_SHIFT;

    if (phys_pool.va_map_overflow || alias->mapping_generation < phys_pool.alias_global_generation
            || last - region >= GAMEOS_PHYSICAL_ALIAS_REGIONS) return FALSE;
    for (; region <= last; ++region)
        if (phys_pool.alias_regions[phys_alias_region_slot( region )] > alias->mapping_generation) return FALSE;
    return TRUE;
}

static BOOL phys_batch_mappings_unchanged_locked( const struct gameos_physical_alias_index *index )
{
    UINT32 i;

    if (phys_pool.va_map_overflow || index->generation < phys_pool.alias_global_generation) return FALSE;
    for (i = 0; i < ARRAY_SIZE(index->regions); ++i)
    {
        UINT64 mask = index->regions[i];

        while (mask)
        {
            UINT32 slot = i * 64 + __builtin_ctzll( mask );

            if (phys_pool.alias_regions[slot] > index->generation) return FALSE;
            mask &= mask - 1;
        }
    }
    return TRUE;
}

static NTSTATUS check_phys_alias_locked( struct phys_alias *alias )
{
    if (!alias->size) return STATUS_INVALID_PARAMETER;
    if (((alias->mapping_generation != phys_pool.mapping_generation && !phys_alias_mappings_unchanged_locked( alias ))
            || (alias->has_holes && alias->protection_generation != vprot_gen))
            && !phys_alias_frames_locked( alias, TRUE )) return STATUS_NOT_MAPPED_VIEW;
    alias->mapping_generation = phys_pool.mapping_generation;
    alias->protection_generation = vprot_gen;
    return STATUS_SUCCESS;
}

NTSTATUS gameos_check_physical_aliases( struct gameos_physical_alias_batch *batch, ULONG size,
        struct gameos_physical_alias_index *index )
{
    const SIZE_T header = offsetof( struct gameos_physical_alias_batch, checks );
    NTSTATUS status = STATUS_INVALID_PARAMETER;
    BOOL all_current = TRUE, indexed;
    sigset_t sigset;
    UINT32 count, i;

    if (!batch || size < header || (size - header) % sizeof(*batch->checks)) return STATUS_INVALID_PARAMETER;
    count = (size - header) / sizeof(*batch->checks);
    if (count != batch->count) return STATUS_INVALID_PARAMETER;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!phys_pool.va_map) goto done;
    indexed = index && index->generation && index->generation == batch->mapping_generation
            && index->generation <= phys_pool.mapping_generation;
    if ((!index || indexed) && (batch->mapping_generation == phys_pool.mapping_generation
            || (indexed && phys_batch_mappings_unchanged_locked( index )))
            && (!(batch->flags & GAMEOS_PHYSICAL_ALIASES_TRACK_HOLES)
                || batch->protection_generation == vprot_gen))
    {
        batch->flags |= GAMEOS_PHYSICAL_ALIASES_UNCHANGED;
        batch->mapping_generation = phys_pool.mapping_generation;
    }
    else
    {
        batch->flags = 0;
        if (index && !indexed) memset( index->regions, 0, sizeof(index->regions) );
        for (i = 0; i < count; ++i)
        {
            struct gameos_physical_alias_check *check = &batch->checks[i];
            struct phys_alias *alias = find_phys_alias_locked( check->cookie, FALSE );

            check->status = alias ? check_phys_alias_locked( alias ) : STATUS_INVALID_PARAMETER;
            if (check->status) all_current = FALSE;
            if (alias && alias->has_holes) batch->flags |= GAMEOS_PHYSICAL_ALIASES_TRACK_HOLES;
            if (index && !indexed && alias && !check->status) phys_index_alias_locked( index, alias );
        }
        batch->mapping_generation = all_current ? phys_pool.mapping_generation : 0;
    }
    if (index) index->generation = batch->mapping_generation;
    batch->protection_generation = vprot_gen;
    status = STATUS_SUCCESS;
done:
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}

static void release_phys_alias_locked( struct phys_alias *alias )
{
    SIZE_T i, frame_size = phys_pool.frame_size;
    UINT32 index = alias->cookie;
    struct phys_alias_slot *slot = &phys_pool.alias_slots[index];

    slot->alias = NULL;
    /* A delayed consumer must never resolve to a recycled lease. */
    if (slot->generation != ~0u)
    {
        slot->next = phys_pool.free_alias_slot;
        phys_pool.free_alias_slot = index;
    }
    for (i = 0; i < alias->count; ++i)
    {
        UINT32 idx = alias->tiles[i].frame;

        if (!idx) continue;
        if (alias->storage) --phys_storage_pins[idx];
        else --phys_pool.pins[idx];
        if (phys_frame_pinned_locked( idx ) || phys_frame_allocation_locked( idx )) continue;
        /* A guest free can race a storage write or an older GPU backing. */
#if defined(__linux__) && defined(FALLOC_FL_PUNCH_HOLE) && defined(FALLOC_FL_KEEP_SIZE)
        if (!fallocate( phys_pool.fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                        (off_t)idx * frame_size, frame_size )) continue;
#endif
        memset( alias->base ? alias->base + i * frame_size : phys_pool.frame_view + (SIZE_T)idx * frame_size,
                0, frame_size );
    }
    if (alias->base) munmap( alias->base, alias->count * frame_size );
    free( alias );
}

static NTSTATUS ensure_phys_pool_locked(void);

static BOOL insert_phys_alias_locked( struct phys_alias *alias )
{
    struct phys_alias_slot *slot;
    UINT32 index;

    if (!phys_pool.free_alias_slot)
    {
        UINT32 capacity = phys_pool.alias_capacity ? 2 * phys_pool.alias_capacity : 32;
        UINT32 first = max( phys_pool.alias_capacity, 1 );
        SIZE_T bytes;

        if (capacity <= phys_pool.alias_capacity || __builtin_mul_overflow( capacity, sizeof(*slot), &bytes )
                || !(slot = realloc( phys_pool.alias_slots, bytes ))) return FALSE;
        for (index = first; index < capacity; ++index)
            slot[index] = (struct phys_alias_slot){.next = index + 1};
        slot[capacity - 1].next = 0;
        phys_pool.alias_slots = slot;
        phys_pool.alias_capacity = capacity;
        phys_pool.free_alias_slot = first;
    }
    index = phys_pool.free_alias_slot;
    slot = &phys_pool.alias_slots[index];
    phys_pool.free_alias_slot = slot->next;
    alias->cookie = (UINT64)++slot->generation << 32 | index;
    slot->alias = alias;
    return TRUE;
}

static NTSTATUS refresh_phys_alias_locked( struct phys_alias *alias,
        struct gameos_physical_tile_changes *output, ULONG size )
{
    const SIZE_T header = offsetof( struct gameos_physical_tile_changes, changes );
    const SIZE_T frame_size = phys_pool.frame_size;
    const UINT_PTR first = alias->address & ~(frame_size - 1);
    BOOL skip_regions, has_holes = alias->has_holes;
    struct phys_alias *retired = NULL;
    UINT32 i = 0, count = 0, retire_count = 0, capacity;

    if (!output || size < header || (size - header) % sizeof(*output->changes)) return STATUS_INVALID_PARAMETER;
    if (!alias->size || !alias->mixed || alias->base) return STATUS_INVALID_PARAMETER;
    output->retired_cookie = output->count = output->reserved = 0;
    capacity = (size - header) / sizeof(*output->changes);
    skip_regions = phys_alias_can_skip_regions_locked( alias );
    while (i < alias->count)
    {
        UINT_PTR frame = first + i * frame_size;
        SIZE_T clean = skip_regions ? phys_alias_clean_frames_locked( alias, frame, alias->count - i ) : 0;
        struct gameos_physical_tile tile = {0};

        if (clean)
        {
            i += clean;
            continue;
        }
        if (!phys_read_alias_tile_locked( alias, frame, &tile, &has_holes )) return STATUS_NOT_MAPPED_VIEW;
        if (memcmp( &tile, &alias->tiles[i], sizeof(tile) ))
        {
            if (count == capacity) return STATUS_BUFFER_TOO_SMALL;
            output->changes[count++] = (struct gameos_physical_tile_change){i, 0, tile};
            if (alias->tiles[i].frame && alias->tiles[i].frame != tile.frame) ++retire_count;
        }
        ++i;
    }
    if (retire_count)
    {
        if (!(retired = calloc( 1, sizeof(*retired) + retire_count * sizeof(*retired->tiles) ))) return STATUS_NO_MEMORY;
        if (!insert_phys_alias_locked( retired ))
        {
            free( retired );
            return STATUS_NO_MEMORY;
        }
        output->retired_cookie = retired->cookie;
    }
    for (i = 0; i < count; ++i)
    {
        const struct gameos_physical_tile_change *change = &output->changes[i];
        struct gameos_physical_tile *old = &alias->tiles[change->index];
        UINT32 frame = change->tile.frame;

        if (old->frame != frame)
        {
            if (old->frame) retired->tiles[retired->count++] = *old;
            if (frame && !phys_pool.pins[frame]++)
                phys_note_frame_writes_locked( frame, (1u << (frame_size / page_size)) - 1, FALSE );
        }
        *old = change->tile;
    }
    alias->has_holes = has_holes;
    alias->mapping_generation = phys_pool.mapping_generation;
    alias->protection_generation = vprot_gen;
    output->count = count;
    return STATUS_SUCCESS;
}

/* The shared view supplies stable addresses. The lease pins, not the
 * mapping, protect the contents against allocation reuse. */
static BOOL ensure_phys_frame_view_locked(void)
{
    if (!phys_pool.frame_view)
        phys_pool.frame_view = mmap( NULL, phys_pool.total_pages * phys_pool.frame_size,
                PROT_READ | PROT_WRITE, MAP_SHARED, phys_pool.fd, 0 );
    return phys_pool.frame_view != MAP_FAILED;
}

NTSTATUS gameos_physical_alias( ULONG op, struct gameos_physical_alias *args, void *map, ULONG map_size )
{
    BOOL by_frame = op == GAMEOS_ACQUIRE_PHYSICAL_TILES_BY_FRAME;
    BOOL mixed = by_frame || op == GAMEOS_ACQUIRE_PHYSICAL_TILES;
    const SIZE_T header_size = mixed ? offsetof( struct gameos_physical_tiles, tiles )
            : offsetof( struct gameos_physical_frame_map, frames );
    struct gameos_physical_frame_map *frames = mixed ? NULL : map;
    struct gameos_physical_tiles *tiles = mixed ? map : NULL;
    SIZE_T entry_size = mixed ? sizeof(*tiles->tiles) : sizeof(*frames->frames);
    struct phys_alias *alias;
    SIZE_T frame_size, count, size, i;
    UINT_PTR address = args->address;
    sigset_t sigset;
    NTSTATUS status = STATUS_INVALID_PARAMETER;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!phys_pool.va_map && mixed && address && address == args->address && args->size
            && args->size <= ~(UINT_PTR)0 - address)
    {
        const struct file_view *view = find_view( (void *)address, args->size );
        if (view && (view->protect & VPROT_PHYSICAL))
        {
            if ((status = ensure_phys_pool_locked())) goto done;
            status = STATUS_NO_MEMORY;
        }
    }
    if (!phys_pool.va_map) goto done;
    status = STATUS_INVALID_PARAMETER;
    frame_size = phys_pool.frame_size;
    if (op != GAMEOS_ACQUIRE_PHYSICAL_ALIAS && !mixed)
    {
        if (!(alias = find_phys_alias_locked( args->cookie, FALSE ))) goto done;
        if (op == GAMEOS_CHECK_PHYSICAL_ALIAS)
            status = check_phys_alias_locked( alias );
        else if (op == GAMEOS_REFRESH_PHYSICAL_TILES_BY_FRAME)
            status = refresh_phys_alias_locked( alias, map, map_size );
        else
        {
            release_phys_alias_locked( alias );
            status = STATUS_SUCCESS;
        }
        goto done;
    }
    args->base = args->mapped_size = args->offset = args->cookie = 0;
    if ((map_size || mixed) && !map) goto done;
    if (map)
    {
        if (map_size < header_size)
        {
            status = STATUS_BUFFER_TOO_SMALL;
            goto done;
        }
        if (tiles) tiles->frame_size = tiles->frame_count = tiles->flags = tiles->reserved = 0;
        else frames->frame_size = frames->frame_count = 0;
    }
    if (phys_pool.file_backed)
    {
        /* File-backed pages use the normal snapshot/upload path. */
        status = STATUS_NOT_SUPPORTED;
        goto done;
    }
    if (by_frame && frame_size > ~(SIZE_T)0 / phys_pool.total_pages)
    {
        status = STATUS_NOT_SUPPORTED;
        goto done;
    }
    if (!address || address != args->address || !args->size || args->size > ~(UINT_PTR)0 - address
            || args->size > (UINT64)phys_pool.total_pages * frame_size) goto done;
    count = 1 + (((address & (frame_size - 1)) + args->size - 1) / frame_size);
    if (count > phys_pool.total_pages || count > ~(SIZE_T)0 / frame_size) goto done;
    if (map && count > (map_size - header_size) / entry_size)
    {
        if (tiles)
        {
            tiles->frame_size = frame_size;
            tiles->frame_count = count;
        }
        else
        {
            frames->frame_size = frame_size;
            frames->frame_count = count;
        }
        status = STATUS_BUFFER_TOO_SMALL;
        goto done;
    }
    size = count * frame_size;
    status = STATUS_NO_MEMORY;
    if (!(alias = malloc( sizeof(*alias) + count * sizeof(*alias->tiles) ))) goto done;
    alias->address = address;
    alias->size = args->size;
    alias->count = count;
    alias->mixed = mixed;
    alias->storage = FALSE;
    if (!phys_alias_frames_locked( alias, FALSE ))
    {
        free( alias );
        status = STATUS_NOT_MAPPED_VIEW;
        goto done;
    }
    alias->base = NULL;
    if (by_frame)
    {
        if (!ensure_phys_frame_view_locked())
        {
            free( alias );
            status = STATUS_NOT_SUPPORTED;
            goto done;
        }
    }
    else
    {
        if ((alias->base = mmap( NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0 )) == MAP_FAILED)
        {
            free( alias );
            goto done;
        }
        for (i = 0; i < count; )
        {
            UINT32 frame = alias->tiles[i].frame;
            SIZE_T n = 1;
            if (!frame)
            {
                ++i;
                continue;
            }
            while (i + n < count && alias->tiles[i + n].frame == frame + n) ++n;
            if (mmap( alias->base + i * frame_size, n * frame_size, PROT_READ | PROT_WRITE,
                    MAP_SHARED | MAP_FIXED, phys_pool.fd, (off_t)frame * frame_size ) == MAP_FAILED)
            {
                munmap( alias->base, size );
                free( alias );
                goto done;
            }
            i += n;
        }
    }
    if (!insert_phys_alias_locked( alias ))
    {
        if (alias->base) munmap( alias->base, size );
        free( alias );
        goto done;
    }
    for (i = 0; i < count; ++i)
    {
        UINT32 frame = alias->tiles[i].frame;
        if (frame && !phys_pool.pins[frame]++)
            phys_note_frame_writes_locked( frame, (1u << (frame_size / page_size)) - 1, FALSE );
    }
    alias->mapping_generation = phys_pool.mapping_generation;
    alias->protection_generation = vprot_gen;
    args->base = (UINT_PTR)(by_frame ? phys_pool.frame_view : alias->base);
    args->mapped_size = by_frame ? phys_pool.total_pages * frame_size : size;
    args->offset = address & (frame_size - 1);
    args->cookie = alias->cookie;
    if (tiles)
    {
        const struct file_view *view = find_view( (void *)address, args->size );
        tiles->frame_size = frame_size;
        tiles->frame_count = count;
        if (view && (view->protect & VPROT_PHYSICAL)) tiles->flags = GAMEOS_PHYSICAL_TILES_RESERVED;
        memcpy( tiles->tiles, alias->tiles, count * sizeof(*tiles->tiles) );
    }
    else if (frames)
    {
        frames->frame_size = frame_size;
        frames->frame_count = count;
        for (i = 0; i < count; ++i) frames->frames[i] = alias->tiles[i].frame;
    }
    status = STATUS_SUCCESS;
done:
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}

NTSTATUS gameos_query_physical_allocations( struct gameos_physical_allocation *allocations, ULONG count )
{
    sigset_t sigset;
    ULONG i;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    for (i = 0; i < count; ++i)
        allocations[i].allocation = phys_frame_allocation_locked( allocations[i].frame );
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return STATUS_SUCCESS;
}

NTSTATUS gameos_query_physical_mappings( const struct gameos_physical_mapping_query *query,
        ULONG query_size, struct gameos_physical_mappings *mappings, ULONG mappings_size )
{
    const SIZE_T query_header = offsetof( struct gameos_physical_mapping_query, frames );
    const SIZE_T mappings_header = offsetof( struct gameos_physical_mappings, mappings );
    NTSTATUS status = STATUS_INVALID_PARAMETER;
    UINT32 i, frame_count, capacity, count = 0, previous = 0;
    BOOL changed;
    sigset_t sigset;
    UINT64 generation, key;

    if (!query || query_size < query_header || (query_size - query_header) % sizeof(*query->frames))
        return STATUS_INVALID_PARAMETER;
    frame_count = (query_size - query_header) / sizeof(*query->frames);
    if (frame_count != query->frame_count) return STATUS_INVALID_PARAMETER;
    generation = query->generation;
    if (!mappings || mappings_size < mappings_header) return STATUS_BUFFER_TOO_SMALL;
    capacity = (mappings_size - mappings_header) / sizeof(*mappings->mappings);
    mappings->generation = 0;
    mappings->mapping_count = 0;
    mappings->page_size = page_size;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!phys_pool.va_map || phys_pool.file_backed || phys_pool.va_map_overflow)
    {
        status = STATUS_NOT_SUPPORTED;
        goto done;
    }

    changed = generation != phys_pool.mapping_generation;
    for (i = 0; i < frame_count; ++i)
    {
        UINT32 frame = query->frames[i];
        if (frame <= previous || frame >= phys_pool.total_pages || !phys_pool.pins[frame]) goto done;
        previous = frame;
        if (!changed) continue;
        for (key = phys_pool.alias_heads[frame]; key; )
        {
            const struct phys_va_entry *entry = phys_va_slot_locked( key );
            if (count < capacity)
            {
                mappings->mappings[count].address = key << page_shift;
                mappings->mappings[count].frame = frame;
                mappings->mappings[count].pages = entry->valid_pages;
            }
            ++count;
            key = entry->next_alias;
        }
    }
    mappings->mapping_count = count;
    if (count > capacity)
        status = STATUS_BUFFER_TOO_SMALL;
    else
    {
        mappings->generation = phys_pool.mapping_generation;
        status = STATUS_SUCCESS;
    }
done:
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}

NTSTATUS gameos_validate_physical_mappings( const struct gameos_physical_mapping_index *index,
        UINT64 *generation, BOOL watch_layout )
{
    NTSTATUS status = STATUS_RETRY;
    UINT32 i;
    sigset_t sigset;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!phys_pool.va_map || phys_pool.file_backed || phys_pool.va_map_overflow)
    {
        status = STATUS_NOT_SUPPORTED;
        goto done;
    }
    if (!index->generation || index->generation > phys_pool.mapping_generation
            || index->generation < phys_pool.mapping_history_floor) goto done;
    for (i = 0; i < GAMEOS_MAPPING_HISTORY; ++i)
    {
        const struct phys_mapping_change *change = &phys_pool.mapping_history[
                (phys_pool.next_mapping_change - 1 - i) % GAMEOS_MAPPING_HISTORY];
        BOOL before, after;

        if (change->generation <= index->generation) break;
        before = change->before && (index->frames[change->before / 64] & (1ull << (change->before % 64)));
        after = change->after && (index->frames[change->after / 64] & (1ull << (change->after % 64)));
        if ((before || after) && !(watch_layout && before && after && change->full_replacement)) goto done;
    }
    *generation = phys_pool.mapping_generation;
    status = STATUS_SUCCESS;
done:
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}

static BOOL phys_watch_contains( const struct gameos_watch_interval *ranges, UINT32 count, UINT64 address )
{
    UINT32 first = 0, end = count;

    while (first < end)
    {
        UINT32 mid = first + (end - first) / 2;

        if (ranges[mid].end <= address) first = mid + 1;
        else end = mid;
    }
    return first < count && ranges[first].start <= address;
}

static BOOL phys_watch_check_frame_locked( const struct gameos_physical_watch_coverage *coverage,
        UINT32 count, UINT32 frame, BOOL watched )
{
    const UINT32 full = (1u << (phys_pool.frame_size / page_size)) - 1;
    UINT64 key;

    if (!frame || frame >= phys_pool.total_pages || (watched && !phys_pool.pins[frame])) return FALSE;
    for (key = phys_pool.alias_heads[frame]; key; )
    {
        const struct phys_va_entry *entry = phys_va_slot_locked( key );

        if (phys_watch_contains( coverage->ranges, count, key << page_shift ) != watched
                || (watched && entry->valid_pages != full)) return FALSE;
        key = entry->next_alias;
    }
    return TRUE;
}

NTSTATUS gameos_validate_physical_watch_coverage( const struct gameos_physical_watch_coverage *coverage,
        ULONG count, struct gameos_physical_mapping_index *index )
{
    const UINT_PTR region_size = (UINT_PTR)1 << GAMEOS_ALIAS_REGION_SHIFT;
    NTSTATUS status = STATUS_RETRY;
    UINT32 i, changed = 0;
    UINT64 last = 0;
    sigset_t sigset;
    UINT32 stride, full;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!phys_pool.va_map || phys_pool.file_backed || phys_pool.va_map_overflow)
    {
        status = STATUS_NOT_SUPPORTED;
        goto done;
    }
    if (!index->generation || index->generation > phys_pool.mapping_generation
            || index->generation < phys_pool.mapping_history_floor
            || index->generation < phys_pool.alias_global_generation
            || coverage->recheck_count > ARRAY_SIZE(coverage->recheck_frames)) goto done;
    stride = phys_pool.frame_size / page_size;
    full = (1u << stride) - 1;
    for (i = 0; i < coverage->recheck_count; ++i)
    {
        UINT32 frame = coverage->recheck_frames[i];

        if (frame >= GAMEOS_PHYSICAL_MAX_FRAMES) goto done;
        if ((index->frames[frame / 64] & (1ull << (frame % 64)))
                && !phys_watch_check_frame_locked( coverage, count, frame, TRUE )) goto done;
    }

    /* A frame entering or leaving the set can change coverage even when
     * none of its guest addresses changed. Check all of its current aliases. */
    for (i = 0; i < ARRAY_SIZE(index->frames); ++i)
    {
        UINT64 frames = index->frames[i] ^ coverage->frames[i];

        while (frames)
        {
            UINT32 bit = __builtin_ctzll( frames );
            BOOL watched = !!(index->frames[i] & (1ull << bit));

            if (++changed > 64 || !phys_watch_check_frame_locked( coverage, count, i * 64 + bit, watched ))
                goto done;
            frames &= frames - 1;
        }
    }

    /* Leased frames can gain aliases outside the old coverage. The
     * mapping history contains even changes that leave no dirty bytes. */
    for (i = 0; i < GAMEOS_MAPPING_HISTORY; ++i)
    {
        const struct phys_mapping_change *change = &phys_pool.mapping_history[
                (phys_pool.next_mapping_change - 1 - i) % GAMEOS_MAPPING_HISTORY];
        UINT32 frame = change->after;

        if (change->generation <= index->generation) break;
        if (frame && (index->frames[frame / 64] & (1ull << (frame % 64)))
                && (++changed > 64 || !phys_watch_check_frame_locked( coverage, count, frame, TRUE ))) goto done;
    }

    /* Conversely, old intervals can lose coverage. Region generations
     * include changes to addresses even after the last physical pin drops. */
    for (i = 0; i < count; ++i)
    {
        UINT64 start = coverage->ranges[i].start, end = coverage->ranges[i].end;

        if (start < last || end <= start || (UINT_PTR)end != end
                || ((start | end) & (phys_pool.frame_size - 1))) goto done;
        last = end;
        while (start < end)
        {
            UINT64 stop = start + min( end - start, region_size - (start & (region_size - 1)) );
            UINT32 region = phys_alias_region_slot( start >> GAMEOS_ALIAS_REGION_SHIFT );

            if (phys_pool.alias_regions[region] > index->generation)
            {
                for (; start < stop; start += phys_pool.frame_size)
                {
                    const struct phys_va_entry *entry = phys_va_slot_locked( start >> page_shift );
                    UINT32 frame;

                    if (!entry || !entry->key || entry->valid_pages != full) goto done;
                    frame = entry->pfn / stride;
                    if (!(index->frames[frame / 64] & (1ull << (frame % 64)))) goto done;
                }
            }
            start = stop;
        }
    }
    index->generation = phys_pool.mapping_generation;
    status = STATUS_SUCCESS;
done:
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}

static UINT32 phys_frame_write_mask_locked( UINT32 frame, UINT64 epoch, UINT32 page_count )
{
    UINT32 i, pages = 0;

    for (i = 0; i < page_count; ++i)
        if (phys_pool.writes[frame].pages[i] > epoch) pages |= 1u << i;
    return pages;
}

NTSTATUS gameos_query_physical_writes( struct gameos_physical_writes *writes, ULONG size,
        const UINT32 *frames, ULONG frame_count, const UINT64 *frame_bits )
{
    const SIZE_T header = offsetof( struct gameos_physical_writes, frames );
    NTSTATUS status = STATUS_INVALID_PARAMETER;
    UINT32 i, count, page_count, previous = 0, out = 0;
    sigset_t sigset;
    UINT64 epoch;

    if (!writes || size < header || (size - header) % sizeof(*writes->frames))
        return STATUS_INVALID_PARAMETER;
    count = (size - header) / sizeof(*writes->frames);
    if (frames)
    {
        if (count < frame_count) return STATUS_BUFFER_TOO_SMALL;
        count = frame_count;
    }
    else if (!frame_bits && count != writes->frame_count) return STATUS_INVALID_PARAMETER;
    epoch = writes->epoch;
    if (!use_kernel_writewatch || enable_write_exceptions || host_page_size != 4096 || page_size != 4096)
        return STATUS_NOT_SUPPORTED;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!phys_pool.va_map || phys_pool.file_backed || phys_pool.va_map_overflow)
    {
        status = STATUS_NOT_SUPPORTED;
        goto done;
    }
    /* Close the lock-free validation path before the first physical
     * observation. A collector which already passed the gate is counted. */
    if (!phys_pool.writes) __atomic_store_n( &watch_views_disabled, TRUE, __ATOMIC_SEQ_CST );
    if (__atomic_load_n( &phys_watch_batches, __ATOMIC_SEQ_CST ))
    {
        status = STATUS_RETRY;
        goto done;
    }
    if (epoch > phys_pool.write_epoch) goto done;
    if (frame_bits && (!epoch || phys_pool.write_epoch - epoch > GAMEOS_WRITE_HISTORY))
    {
        status = STATUS_RETRY;
        goto done;
    }
    if (!phys_pool.writes)
    {
        struct phys_frame_writes *pool = anon_mmap_alloc( phys_pool.total_pages * sizeof(*pool),
                PROT_READ | PROT_WRITE );
        if (pool == MAP_FAILED)
        {
            status = STATUS_NO_MEMORY;
            goto done;
        }
        phys_pool.write_epoch = 1;
        __atomic_store_n( &phys_pool.writes, pool, __ATOMIC_RELEASE );
    }

    page_count = phys_pool.frame_size / page_size;
    if (frame_bits)
    {
        UINT64 seq;

        for (seq = epoch; seq != phys_pool.write_epoch; )
        {
            UINT32 frame;

            ++seq;
            frame = phys_pool.write_history[seq % GAMEOS_WRITE_HISTORY];

            /* Emit each frame once. The existing per-page epochs retain
             * earlier writes to the same frame within the query window. */
            if (phys_pool.last_frame_write[frame] != seq || !(frame_bits[frame / 64] & (1ull << (frame % 64)))
                    || !phys_pool.pins[frame]) continue;
            if (out == count)
            {
                status = STATUS_BUFFER_TOO_SMALL;
                goto done;
            }
            writes->frames[out++] = (struct gameos_physical_write){frame, phys_frame_write_mask_locked( frame, epoch, page_count )};
        }
    }
    else
        for (i = 0; i < count; ++i)
        {
            UINT32 frame = frames ? frames[i] : writes->frames[i].frame, pages = 0;
            if (frame <= previous || frame >= phys_pool.total_pages || !phys_pool.pins[frame]) goto done;
            previous = frame;
            if (!epoch)
                pages = (1u << page_count) - 1;
            else if (phys_pool.last_frame_write[frame] > epoch)
                pages = phys_frame_write_mask_locked( frame, epoch, page_count );
            if (!frames) writes->frames[out++].pages = pages;
            else if (pages) writes->frames[out++] = (struct gameos_physical_write){frame, pages};
        }
    writes->frame_count = out;
    writes->epoch = phys_pool.observed_write_epoch = phys_pool.write_epoch;
    status = STATUS_SUCCESS;
done:
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}

static void phys_va_forget_range_locked( const void *base, SIZE_T size )
{
    UINT_PTR start = (UINT_PTR)base, end = start + size, frame;
    if (!phys_pool.va_map) return;
    for (frame = start & ~(phys_pool.frame_size - 1); frame < end; frame += phys_pool.frame_size)
    {
        struct phys_va_entry *entry = phys_va_slot_locked( frame >> page_shift );
        unsigned int lo = (max( start, frame ) - frame) >> page_shift;
        unsigned int hi = (min( end - frame, phys_pool.frame_size ) + page_mask) >> page_shift;
        unsigned int mask = (1u << hi) - (1u << lo);
        if (!entry || !entry->key || !(entry->valid_pages & mask)) continue;
        if (!(entry->valid_pages & ~mask))
            phys_va_map_del_locked( (void *)frame );
        else
        {
            phys_note_mapping_writes_locked( entry, mask, FALSE );
            entry->valid_pages &= ~mask;
            phys_note_mapping_change_locked( frame, entry->pfn / (phys_pool.frame_size / page_size), 0, FALSE );
        }
    }
}

static int create_phys_backing_fd( SIZE_T total_bytes )
{
    int fd = -1;
#if defined(__linux__) && defined(__NR_memfd_create)
    fd = syscall( __NR_memfd_create, "wine-gameos-phys", 1u /* MFD_CLOEXEC */ );
#endif
    if (fd == -1)
    {
        char tmpl[] = "/tmp/wine-phys-XXXXXX";
        fd = mkstemp( tmpl );
        if (fd != -1) unlink( tmpl );
    }
    if (fd != -1 && ftruncate( fd, (off_t)total_bytes ) != 0)
    {
        close( fd );
        return -1;
    }
    return fd;
}

static NTSTATUS create_phys_backing_file( const char *dir, SIZE_T total_bytes )
{
#if defined(O_TMPFILE) && defined(HAVE_POSIX_FALLOCATE)
    NTSTATUS status;
    int fd;

    if (dir[0] != '/') return STATUS_INVALID_PARAMETER;
    if ((fd = open( dir, O_TMPFILE | O_RDWR | O_CLOEXEC, 0600 )) == -1) return errno_to_status( errno );
    if (ftruncate( fd, total_bytes ) == -1)
    {
        status = errno_to_status( errno );
        close( fd );
        return status;
    }
    phys_pool.fd = fd;
    phys_pool.file_backed = TRUE;
    return STATUS_SUCCESS;
#else
    return STATUS_NOT_SUPPORTED;
#endif
}

static NTSTATUS ensure_phys_pool_locked(void)
{
    const char *dir;
    SIZE_T size;
    NTSTATUS status;

    if (phys_pool.fd != -1) return STATUS_SUCCESS;
    phys_pool.frame_size = is_gameos_mode() ? GAMEOS_PHYS_PAGE_SIZE : page_size;
    phys_pool.total_pages = GAMEOS_PHYS_MAX_PAGES;
    phys_pool.allocated_pages = 0;
    phys_pool.next_hint = 1; /* keep PFN 0 unused as sentinel */
    memset( phys_pool.bitmap, 0, sizeof(phys_pool.bitmap) );
    phys_pool.bitmap[0] |= 1ull; /* reserve PFN 0 */
    size = (SIZE_T)phys_pool.total_pages * phys_pool.frame_size;
    dir = is_gameos_mode() ? getenv( "WINE_GAMEOS_PHYSICAL_BACKING_DIR" ) : NULL;
    if (dir && *dir)
    {
        if ((status = create_phys_backing_file( dir, size )))
        {
            WARN( "Cannot create GameOS physical backing file, status %#x\n", (unsigned int)status );
            return status;
        }
    }
    else if ((phys_pool.fd = create_phys_backing_fd( size )) == -1) return STATUS_NO_MEMORY;
    if (!phys_pool.va_map)
    {
        void *m = anon_mmap_alloc( GAMEOS_VA_MAP_CAP * sizeof(struct phys_va_entry), PROT_READ | PROT_WRITE );
        if (m != MAP_FAILED)
        {
            phys_pool.va_map = m;
            phys_pool.va_map_count = 0;
        }
    }
    return STATUS_SUCCESS;
}

/* Reserve space before exposing writable file-backed mappings. A sparse
 * mapping can otherwise raise SIGBUS when the filesystem fills. */
static NTSTATUS reserve_phys_backing( const ULONG_PTR *pfns, SIZE_T stride, ULONG_PTR *count )
{
#ifdef HAVE_POSIX_FALLOCATE
    ULONG_PTR i = 0;
    int error = 0;

    while (i < *count)
    {
        ULONG_PTR end = i + 1;

        while (end < *count && pfns[end] == pfns[end - 1] + stride) ++end;
        error = posix_fallocate( phys_pool.fd, (off_t)pfns[i] * page_size, (end - i) * phys_pool.frame_size );
        if (error) break;
        i = end;
    }
    if (error)
    {
        ULONG_PTR j;

        for (j = i; j < *count; ++j)
        {
            ULONG_PTR frame = pfns[j] / stride;
            phys_pool.bitmap[frame / 64] &= ~(1ull << (frame % 64));
        }
        phys_pool.allocated_pages -= *count - i;
        *count = i;
        if (!i) return errno_to_status( error );
    }
    return STATUS_SUCCESS;
#else
    return STATUS_NOT_SUPPORTED;
#endif
}

NTSTATUS gameos_create_physical_section( HANDLE *handle, ACCESS_MASK access,
                                         const OBJECT_ATTRIBUTES *attr, const LARGE_INTEGER *size,
                                         ULONG protect, ULONG sec_flags, HANDLE partition )
{
    sigset_t sigset;
    NTSTATUS status;
    HANDLE h;

    TRACE( "(%p, %#x, %p, %p, %#x, %#x, %p)\n", handle, access, attr, size, protect, sec_flags, partition );
    if (!handle) return STATUS_INVALID_PARAMETER;
    *handle = 0;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    status = ensure_phys_pool_locked();
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    if (status) return status;

    status = NtCreateEvent( &h, EVENT_ALL_ACCESS, NULL, NotificationEvent, FALSE );
    if (status) return status;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (phys_pool.section_count < ARRAY_SIZE(phys_pool.section_handles))
        phys_pool.section_handles[phys_pool.section_count++] = h;
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );

    *handle = h;
    return STATUS_SUCCESS;
}

NTSTATUS gameos_alloc_physical_pages( HANDLE section, ULONG_PTR *count, ULONG_PTR *pfns )
{
    sigset_t sigset;
    NTSTATUS status;
    ULONG_PTR requested, allocated = 0, idx, word, bit;
    SIZE_T pfn_stride;

    if (!count || !pfns) return STATUS_INVALID_PARAMETER;
    requested = *count;
    if (!requested) return STATUS_SUCCESS;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    status = ensure_phys_pool_locked();
    if (!status)
    {
        UINT64 generation = ++phys_pool.allocation_generation;
        /* NT/GameOS user physical PFNs are always in 4 KiB hardware PFN units (64 KiB => stride 16) */
        pfn_stride = phys_pool.frame_size / page_size;
        for (idx = phys_pool.next_hint; idx < phys_pool.total_pages && allocated < requested; idx++)
        {
            word = idx >> 6;
            bit = 1ull << (idx & 63);
            if (!(phys_pool.bitmap[word] & bit) && !phys_frame_pinned_locked( idx ))
            {
                phys_pool.bitmap[word] |= bit;
                phys_pool.allocations[idx] = generation;
                pfns[allocated++] = idx * pfn_stride;
                phys_pool.allocated_pages++;
            }
        }
        if (allocated < requested)
        {
            for (idx = 1; idx < phys_pool.next_hint && allocated < requested; idx++)
            {
                word = idx >> 6;
                bit = 1ull << (idx & 63);
                if (!(phys_pool.bitmap[word] & bit) && !phys_frame_pinned_locked( idx ))
                {
                    phys_pool.bitmap[word] |= bit;
                    phys_pool.allocations[idx] = generation;
                    pfns[allocated++] = idx * pfn_stride;
                    phys_pool.allocated_pages++;
                }
            }
        }
        if (phys_pool.file_backed && allocated) status = reserve_phys_backing( pfns, pfn_stride, &allocated );
        if (allocated) phys_pool.next_hint = ((pfns[allocated - 1] / pfn_stride) + 1) % phys_pool.total_pages;
        if (!phys_pool.next_hint) phys_pool.next_hint = 1;
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );

    *count = allocated;
    return status ? status : (allocated ? STATUS_SUCCESS : STATUS_NO_MEMORY);
}

NTSTATUS gameos_free_physical_pages( HANDLE section, ULONG_PTR *count, ULONG_PTR *pfns )
{
    sigset_t sigset;
    ULONG_PTR i, freed = 0;

    if (!count || !pfns) return STATUS_INVALID_PARAMETER;
    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (phys_pool.fd != -1)
    {
        SIZE_T pfn_stride = phys_pool.frame_size / page_size;
        for (i = 0; i < *count; i++)
        {
            ULONG_PTR pfn = pfns[i];
            ULONG_PTR idx;
            if (!pfn || (pfn % pfn_stride)) continue;
            idx = pfn / pfn_stride;
            if (idx > 0 && idx < phys_pool.total_pages)
            {
                ULONG_PTR word = idx >> 6;
                UINT64 bit = 1ull << (idx & 63);
                if (phys_pool.bitmap[word] & bit)
                {
                    if (mirrors_enabled) mirror_invalidate_locked( idx );
                    if (phys_pool.file_backed)
                    {
                        /* Keep the file's disk blocks reserved. */
                        void *base = mmap( NULL, phys_pool.frame_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                                phys_pool.fd, (off_t)idx * phys_pool.frame_size );
                        if (base == MAP_FAILED) continue;
                        memset( base, 0, phys_pool.frame_size );
                        munmap( base, phys_pool.frame_size );
                    }
#if defined(__linux__) && defined(FALLOC_FL_PUNCH_HOLE) && defined(FALLOC_FL_KEEP_SIZE)
                    else if (!phys_frame_pinned_locked( idx ))
                        fallocate( phys_pool.fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                                (off_t)idx * phys_pool.frame_size, phys_pool.frame_size );
#endif
                    /* Mark the guest allocation freed. Reclaim any pinned
                     * backing when the last alias releases it. */
                    phys_pool.bitmap[word] &= ~bit;
                    if (phys_pool.pins[idx]) phys_note_mapping_change_locked( 0, idx, 0, FALSE );
                    if (phys_pool.file_backed) phys_pool.next_hint = min( phys_pool.next_hint, idx );
                    if (phys_pool.allocated_pages) phys_pool.allocated_pages--;
                    freed++;
                }
            }
        }
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    *count = freed;
    return STATUS_SUCCESS;
}

ULONG_PTR gameos_query_physical_page_count( HANDLE section )
{
    sigset_t sigset;
    ULONG_PTR allocated;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    allocated = phys_pool.allocated_pages;
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return allocated;
}

/***********************************************************************
 *             NtAllocateUserPhysicalPages   (NTDLL.@)
 */
NTSTATUS WINAPI NtAllocateUserPhysicalPages( HANDLE process, ULONG_PTR *count, ULONG_PTR *pfns )
{
    TRACE( "(%p, %p, %p)\n", process, count, pfns );
    if (process != NtCurrentProcess())
    {
        FIXME( "cross-process NtAllocateUserPhysicalPages not supported\n" );
        return STATUS_NOT_SUPPORTED;
    }
    return gameos_alloc_physical_pages( NULL, count, pfns );
}

/***********************************************************************
 *             NtFreeUserPhysicalPages   (NTDLL.@)
 */
NTSTATUS WINAPI NtFreeUserPhysicalPages( HANDLE process, ULONG_PTR *count, ULONG_PTR *pfns )
{
    TRACE( "(%p, %p, %p)\n", process, count, pfns );
    if (process != NtCurrentProcess())
    {
        FIXME( "cross-process NtFreeUserPhysicalPages not supported\n" );
        return STATUS_NOT_SUPPORTED;
    }
    return gameos_free_physical_pages( NULL, count, pfns );
}

static void gameos_record_texture_event_locked( UINT64 start, UINT64 end, UINT32 kind );

static NTSTATUS map_user_physical_pages( void *addr, ULONG_PTR count, ULONG_PTR *pfns, ULONG_PTR *mapped )
{
    sigset_t sigset;
    NTSTATUS status = STATUS_SUCCESS;
    struct file_view *view;
    SIZE_T frame_size, total_bytes;
    ULONG_PTR i;

    if (!addr || !count) return STATUS_INVALID_PARAMETER;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    status = ensure_phys_pool_locked();
    if (!status)
    {
        frame_size = phys_pool.frame_size;
        if (count > ~(SIZE_T)0 / frame_size)
        {
            status = STATUS_INVALID_PARAMETER;
            goto done;
        }
        total_bytes = count * frame_size;
        /* Adjacent scatter addresses can belong to distinct reservations. Only
         * coalesce whole frames contained in the first view. */
        if (((ULONG_PTR)addr & (frame_size - 1)) || !(view = find_view( addr, mapped ? frame_size : total_bytes )))
        {
            status = STATUS_INVALID_PARAMETER;
            goto done;
        }
        if (mapped)
        {
            count = min( count, ((char *)view->base + view->size - (char *)addr) / frame_size );
            total_bytes = count * frame_size;
            *mapped = count;
        }
        if (!pfns)
        {
            if (mmap( addr, total_bytes, PROT_NONE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0 ) == MAP_FAILED)
                status = STATUS_NO_MEMORY;
            else
            {
                set_page_vprot_bits( addr, total_bytes, 0, VPROT_COMMITTED | VPROT_READ | VPROT_WRITE | VPROT_EXEC );
                for (i = 0; i < count; i++)
                    phys_va_map_del_locked( (char *)addr + i * frame_size );
                gameos_record_texture_event_locked( (UINT64)(UINT_PTR)addr,
                        (UINT64)(UINT_PTR)addr + total_bytes, GAMEOS_TEX_EVENT_UNMAP );
            }
        }
        else
        {
            SIZE_T pfn_stride = frame_size / page_size;
            i = 0;
            while (i < count)
            {
                ULONG_PTR pfn = pfns[i], run_len = 1, k;
                char *va = (char *)addr + i * frame_size;
                if (pfn == 0)
                {
                    while (i + run_len < count && pfns[i + run_len] == 0)
                        run_len++;
                    if (mmap( va, run_len * frame_size, PROT_NONE,
                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0 ) == MAP_FAILED)
                    {
                        status = STATUS_NO_MEMORY;
                        break;
                    }
                    set_page_vprot_bits( va, run_len * frame_size, 0,
                                         VPROT_COMMITTED | VPROT_READ | VPROT_WRITE | VPROT_EXEC );
                    for (k = 0; k < run_len; k++)
                        phys_va_map_del_locked( va + k * frame_size );
                    gameos_record_texture_event_locked( (UINT64)(UINT_PTR)va,
                            (UINT64)(UINT_PTR)va + (UINT64)run_len * frame_size, GAMEOS_TEX_EVENT_UNMAP );
                    i += run_len;
                    continue;
                }
                if ((pfn % pfn_stride) != 0)
                {
                    status = STATUS_INVALID_PARAMETER;
                    break;
                }
                {
                    ULONG_PTR run_start = pfn / pfn_stride;
                    if (run_start == 0 || run_start >= phys_pool.total_pages)
                    {
                        status = STATUS_INVALID_PARAMETER;
                        break;
                    }
                    while (i + run_len < count &&
                           pfns[i + run_len] == (run_start + run_len) * pfn_stride &&
                           run_start + run_len < phys_pool.total_pages)
                        run_len++;
                    if (phys_pool.file_backed)
                    {
                        for (k = run_start; k < run_start + run_len; ++k)
                            if (!(phys_pool.bitmap[k / 64] & (1ull << (k % 64)))) break;
                        if (k != run_start + run_len)
                        {
                            status = STATUS_INVALID_PARAMETER;
                            break;
                        }
                    }
                    if (mmap( va, run_len * frame_size, PROT_READ | PROT_WRITE,
                              MAP_SHARED | MAP_FIXED, phys_pool.fd,
                              (off_t)run_start * frame_size ) == MAP_FAILED)
                    {
                        status = STATUS_NO_MEMORY;
                        break;
                    }
                    if (alloc_pages_vprot( va, run_len * frame_size ))
                        set_page_vprot( va, run_len * frame_size, VPROT_COMMITTED | VPROT_READ | VPROT_WRITE );
                    if (view->protect & VPROT_WRITEWATCH)
                        kernel_writewatch_register_range( view, va, run_len * frame_size, FALSE );
                    set_view_physical_mapping( view );
                    for (k = 0; k < run_len; k++)
                        phys_va_map_set_locked( va + k * frame_size, (run_start + k) * pfn_stride );
                    gameos_record_texture_event_locked( (UINT64)(UINT_PTR)va,
                            (UINT64)(UINT_PTR)va + (UINT64)run_len * frame_size, GAMEOS_TEX_EVENT_MAP );
                    i += run_len;
                }
            }
        }
    }
done:
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}

/***********************************************************************
 *             NtMapUserPhysicalPages   (NTDLL.@)
 */
NTSTATUS WINAPI NtMapUserPhysicalPages( void *addr, ULONG_PTR count, ULONG_PTR *pfns )
{
    TRACE( "(%p, %lu, %p)\n", addr, count, pfns );
    return map_user_physical_pages( addr, count, pfns, NULL );
}

struct gameos_page_copy_op
{
    UINT64 dst_va;
    UINT64 src_va;      /* 0 => unmap */
    UINT64 page_count;
    UINT64 flags;       /* bit 0 => repeat single page at src_va */
};

NTSTATUS gameos_copy_page_mappings( const void *ops_in, ULONG op_count )
{
    const struct gameos_page_copy_op *ops = ops_in;
    sigset_t sigset;
    NTSTATUS status;
    ULONG op_i;

    if (!ops || !op_count) return STATUS_SUCCESS;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    status = ensure_phys_pool_locked();
    if (!status && phys_pool.va_map)
    {
        SIZE_T frame_size = phys_pool.frame_size;
        SIZE_T pfn_stride = frame_size / page_size;

        for (op_i = 0; op_i < op_count; op_i++)
        {
            char *dst = (char *)(ULONG_PTR)ops[op_i].dst_va;
            const char *src = (const char *)(ULONG_PTR)ops[op_i].src_va;
            ULONG_PTR count = (ULONG_PTR)ops[op_i].page_count;
            UINT64 flags = ops[op_i].flags;
            SIZE_T total_bytes;
            ULONG_PTR i, k;
            struct file_view *dst_view;

            if (!dst || !count) continue;
            if ((ULONG_PTR)dst & (frame_size - 1)) continue;
            total_bytes = count * frame_size;
            if (!(dst_view = find_view( dst, total_bytes ))) continue;
            if (src) set_view_physical_mapping( dst_view );

            if (!src)
            {
                if (mmap( dst, total_bytes, PROT_NONE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0 ) != MAP_FAILED)
                {
                    set_page_vprot_bits( dst, total_bytes, 0,
                                         VPROT_COMMITTED | VPROT_READ | VPROT_WRITE | VPROT_EXEC );
                    for (i = 0; i < count; i++)
                        phys_va_map_del_locked( dst + i * frame_size );
                    gameos_record_texture_event_locked( (UINT64)(UINT_PTR)dst,
                            (UINT64)(UINT_PTR)dst + total_bytes, GAMEOS_TEX_EVENT_UNMAP );
                }
            }
            else if (flags & 1u)
            {
                ULONG_PTR pfn = phys_va_map_get_locked( src );
                ULONG_PTR run_start = pfn / pfn_stride;
                if (pfn && (pfn % pfn_stride) == 0 && run_start > 0 && run_start < phys_pool.total_pages)
                {
                    for (i = 0; i < count; i++)
                    {
                        char *va = dst + i * frame_size;
                        if (mmap( va, frame_size, PROT_READ | PROT_WRITE,
                                  MAP_SHARED | MAP_FIXED, phys_pool.fd,
                                  (off_t)run_start * frame_size ) == MAP_FAILED)
                            break;
                        phys_va_map_set_locked( va, pfn );
                    }
                    if (i && alloc_pages_vprot( dst, i * frame_size ))
                        set_page_vprot( dst, i * frame_size, VPROT_COMMITTED | VPROT_READ | VPROT_WRITE );
                    if (i && (dst_view->protect & VPROT_WRITEWATCH))
                        kernel_writewatch_register_range( dst_view, dst, i * frame_size, FALSE );
                    if (i)
                        gameos_record_texture_event_locked( (UINT64)(UINT_PTR)dst,
                                (UINT64)(UINT_PTR)dst + (UINT64)i * frame_size, GAMEOS_TEX_EVENT_MAP );
                }
            }
            else
            {
                ULONG_PTR stack_pfns[1024];
                ULONG_PTR *pfns = stack_pfns;
                SIZE_T alloc_bytes = 0;

                if (count > ARRAY_SIZE(stack_pfns))
                {
                    alloc_bytes = (count * sizeof(ULONG_PTR) + page_mask) & ~page_mask;
                    pfns = anon_mmap_alloc( alloc_bytes, PROT_READ | PROT_WRITE );
                    if (pfns == MAP_FAILED) continue;
                }

                for (i = 0; i < count; i++)
                    pfns[i] = phys_va_map_get_locked( src + i * frame_size );

                i = 0;
                while (i < count)
                {
                    ULONG_PTR pfn = pfns[i], run_len = 1;
                    char *va = dst + i * frame_size;
                    if (!pfn || (pfn % pfn_stride) != 0)
                    {
                        while (i + run_len < count && (!pfns[i + run_len] || (pfns[i + run_len] % pfn_stride) != 0))
                            run_len++;
                        if (mmap( va, run_len * frame_size, PROT_NONE,
                                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0 ) != MAP_FAILED)
                        {
                            set_page_vprot_bits( va, run_len * frame_size, 0,
                                                 VPROT_COMMITTED | VPROT_READ | VPROT_WRITE | VPROT_EXEC );
                            for (k = 0; k < run_len; k++)
                                phys_va_map_del_locked( va + k * frame_size );
                            gameos_record_texture_event_locked( (UINT64)(UINT_PTR)va,
                                    (UINT64)(UINT_PTR)va + (UINT64)run_len * frame_size, GAMEOS_TEX_EVENT_UNMAP );
                        }
                        i += run_len;
                        continue;
                    }
                    {
                        ULONG_PTR run_start = pfn / pfn_stride;
                        if (run_start == 0 || run_start >= phys_pool.total_pages)
                        {
                            i++;
                            continue;
                        }
                        while (i + run_len < count &&
                               pfns[i + run_len] == (run_start + run_len) * pfn_stride &&
                               run_start + run_len < phys_pool.total_pages)
                            run_len++;
                        if (mmap( va, run_len * frame_size, PROT_READ | PROT_WRITE,
                                  MAP_SHARED | MAP_FIXED, phys_pool.fd,
                                  (off_t)run_start * frame_size ) != MAP_FAILED)
                        {
                            if (alloc_pages_vprot( va, run_len * frame_size ))
                                set_page_vprot( va, run_len * frame_size, VPROT_COMMITTED | VPROT_READ | VPROT_WRITE );
                            if (dst_view->protect & VPROT_WRITEWATCH)
                                kernel_writewatch_register_range( dst_view, va, run_len * frame_size, FALSE );
                            for (k = 0; k < run_len; k++)
                                phys_va_map_set_locked( va + k * frame_size, (run_start + k) * pfn_stride );
                            gameos_record_texture_event_locked( (UINT64)(UINT_PTR)va,
                                    (UINT64)(UINT_PTR)va + (UINT64)run_len * frame_size, GAMEOS_TEX_EVENT_MAP );
                        }
                        i += run_len;
                    }
                }

                if (alloc_bytes)
                    munmap( pfns, alloc_bytes );
            }
        }
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}

static struct gameos_texture_event gameos_tex_events[GAMEOS_TEX_EVENT_CAPACITY];
static UINT32 gameos_tex_event_count;
static UINT32 gameos_tex_event_overflow;

static void gameos_record_texture_event_locked( UINT64 start, UINT64 end, UINT32 kind )
{
    if (end <= start) return;
    if (gameos_tex_event_count)
    {
        struct gameos_texture_event *prev = &gameos_tex_events[gameos_tex_event_count - 1];
        if (prev->kind == kind && start <= prev->end && end >= prev->start)
        {
            if (start < prev->start) prev->start = start;
            if (end > prev->end) prev->end = end;
            return;
        }
    }
    if (gameos_tex_event_count >= ARRAY_SIZE(gameos_tex_events))
    {
        gameos_tex_event_overflow |= GAMEOS_TEX_EVENT_LOST(kind);
        return;
    }
    gameos_tex_events[gameos_tex_event_count].start = start;
    gameos_tex_events[gameos_tex_event_count].end = end;
    gameos_tex_events[gameos_tex_event_count].kind = kind;
    gameos_tex_events[gameos_tex_event_count].pad = 0;
    gameos_tex_event_count++;
}

NTSTATUS gameos_drain_texture_events( struct gameos_texture_event_batch *batch, ULONG out_len )
{
    ULONG cap;
    UINT32 n;
    sigset_t sigset;

    if (!batch || out_len < sizeof(*batch)) return STATUS_INVALID_PARAMETER;
    cap = (out_len - sizeof(*batch)) / sizeof(batch->events[0]);
    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    n = gameos_tex_event_count;
    while (n > cap)
    {
        --n;
        gameos_tex_event_overflow |= GAMEOS_TEX_EVENT_LOST(gameos_tex_events[n].kind);
    }
    if (n) memcpy( batch->events, gameos_tex_events, n * sizeof(batch->events[0]) );
    batch->count = n;
    batch->overflow = gameos_tex_event_overflow;
    gameos_tex_event_count = 0;
    gameos_tex_event_overflow = 0;
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return STATUS_SUCCESS;
}

/* Storage writes through an alias are invisible to the kernel's per-PTE
 * write watch. Publish to the aliases that exist at completion, not just
 * those that existed when the worker acquired the destination. */
static NTSTATUS notify_storage_frame_locked( UINT32 frame, UINT32 pages, UINT_PTR source )
{
    NTSTATUS status = STATUS_SUCCESS;
    UINT64 key = phys_pool.alias_heads[frame];

    phys_note_frame_writes_locked( frame, pages, FALSE );
    while (key)
    {
        struct phys_va_entry *entry = phys_va_slot_locked( key );
        UINT_PTR alias = (UINT_PTR)key << page_shift;
        unsigned int bits = pages & entry->valid_pages;
        while (alias != source && bits)
        {
            unsigned int first = __builtin_ctz( bits ), n = __builtin_ctz( ~(bits >> first) );
            UINT_PTR begin = alias + first * page_size;
            SIZE_T len = n * page_size;
            gameos_record_texture_event_locked( (UINT64)begin, (UINT64)begin + len, GAMEOS_TEX_EVENT_STORAGE );
#ifdef USE_UFFD_WRITEWATCH
            if (use_kernel_writewatch)
            {
                struct file_view *view = find_view( (void *)begin, len );
                if (view && (view->protect & VPROT_WRITEWATCH))
                {
                    struct uffdio_writeprotect wp = { .range = { begin & ~host_page_mask,
                            ROUND_SIZE( begin, len, host_page_mask ) } };
                    if (ioctl( uffd_fd, UFFDIO_WRITEPROTECT, &wp ) < 0)
                        status = STATUS_UNSUCCESSFUL;
                }
            }
#endif
            bits &= ~(((1u << n) - 1) << first);
        }
        key = entry->next_alias;
    }
    return status;
}

NTSTATUS gameos_notify_storage_write( UINT_PTR address, SIZE_T size, BOOL is_page_dst )
{
    UINT_PTR end = address + size, frame, mask;
    sigset_t sigset;
    NTSTATUS status = STATUS_SUCCESS;

    if (!size || end < address) return STATUS_INVALID_PARAMETER;
    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!is_page_dst)
        gameos_record_texture_event_locked( (UINT64)address, (UINT64)end, GAMEOS_TEX_EVENT_STORAGE );
    if (!phys_pool.va_map) goto done;
    mask = phys_pool.frame_size - 1;
    for (frame = address & ~mask; frame < end; )
    {
        struct phys_va_entry *source = phys_va_slot_locked( frame >> page_shift );
        unsigned int lo = (max( frame, address ) - frame) >> page_shift;
        unsigned int hi = (min( end - frame, phys_pool.frame_size ) + page_mask) >> page_shift;
        unsigned int pages = (1u << hi) - (1u << lo);

        if (source && source->key && notify_storage_frame_locked( source->pfn / (phys_pool.frame_size / page_size),
                pages & source->valid_pages, frame )) status = STATUS_UNSUCCESSFUL;
        if (end - frame <= phys_pool.frame_size) break;
        frame += phys_pool.frame_size;
    }
done:
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}

/* A storage destination names physical frames, not a guest reservation.
 * Pin them across I/O and decompression without creating temporary guest
 * mappings, changing address-space generations or holding virtual_mutex. */
static NTSTATUS begin_storage_write_locked( struct gameos_storage_write *args )
{
    const SIZE_T frame_size = GAMEOS_PHYS_PAGE_SIZE;
    const UINT32 stride = frame_size / page_size;
    UINT32 offset = args->offset, size = args->size, count, i;
    struct phys_alias *alias;

    if (!phys_pool.va_map || phys_pool.va_map_overflow || phys_pool.file_backed
            || phys_pool.frame_size != frame_size || page_size != 4096 || sizeof(void *) != 8)
        return STATUS_NOT_SUPPORTED;
    if (args->cookie || offset >= frame_size || !size || size > ARRAY_SIZE(args->pages) * frame_size - offset)
        return STATUS_INVALID_PARAMETER;
    count = (offset + size + frame_size - 1) / frame_size;
    if (!(alias = calloc( 1, sizeof(*alias) + count * sizeof(*alias->tiles) ))) return STATUS_NO_MEMORY;
    for (i = 0; i < count; ++i)
    {
        UINT64 pfn = args->pages[i], frame = pfn / stride;

        if (pfn % stride || frame >= phys_pool.total_pages || !phys_frame_allocation_locked( frame ))
        {
            free( alias );
            return STATUS_INVALID_PARAMETER;
        }
        alias->tiles[i].frame = frame;
    }
    if (!ensure_phys_frame_view_locked() || !insert_phys_alias_locked( alias ))
    {
        free( alias );
        return STATUS_NO_MEMORY;
    }
    alias->storage = TRUE;
    alias->address = offset;
    alias->size = size;
    alias->count = count;
    for (i = 0; i < count; ++i)
    {
        UINT32 frame = alias->tiles[i].frame;

        ++phys_storage_pins[frame];
        if (mirrors_enabled) mirror_invalidate_locked( frame );
        args->pages[i] = (UINT_PTR)(phys_pool.frame_view + frame * frame_size);
    }
    args->cookie = alias->cookie;
    return STATUS_SUCCESS;
}

static NTSTATUS end_storage_write_locked( const struct gameos_storage_write *args )
{
    struct phys_alias *alias = find_phys_alias_locked( args->cookie, TRUE );
    NTSTATUS status = STATUS_SUCCESS;
    UINT32 i, offset, remaining = args->size;

    if (!alias || remaining > alias->size) return STATUS_INVALID_PARAMETER;
    offset = alias->address;
    for (i = 0; remaining; ++i)
    {
        UINT32 bytes = min( remaining, GAMEOS_PHYS_PAGE_SIZE - offset );
        UINT32 first = offset >> page_shift, end = (offset + bytes + page_mask) >> page_shift;

        if (notify_storage_frame_locked( alias->tiles[i].frame, (1u << end) - (1u << first), 0 ))
            status = STATUS_UNSUCCESSFUL;
        remaining -= bytes;
        offset = 0;
    }
    release_phys_alias_locked( alias );
    return status;
}

NTSTATUS gameos_storage_write( struct gameos_storage_write *args, BOOL begin )
{
    NTSTATUS status;
    sigset_t sigset;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    status = begin ? begin_storage_write_locked( args ) : end_storage_write_locked( args );
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}

/* virtual_mutex held. Keep the two-region limit for partial reads and
 * watches. A fully readable destination can also use a three-region stamp
 * up to the same maximum byte length, independent of start alignment. */
static void gameos_read_layout_epoch( struct gameos_read_epoch *epoch, UINT_PTR address, UINT_PTR end,
                                     BOOL allow_triple )
{
    UINT_PTR first = address >> READ_LAYOUT_REGION_SHIFT, last = (end - 1) >> READ_LAYOUT_REGION_SHIFT;
    UINT64 *region;

    if (first == last) region = &read_layout_regions[first % READ_LAYOUT_REGION_COUNT];
    else if (last - first == 1)
    {
        read_layout_pairs_enabled = TRUE;
        region = &read_layout_pairs[first % READ_LAYOUT_REGION_COUNT];
    }
    else if (allow_triple && end - address <= (2u << READ_LAYOUT_REGION_SHIFT))
    {
        read_layout_triples_enabled = TRUE;
        region = &read_layout_triples[first % READ_LAYOUT_REGION_COUNT];
    }
    else return;
    if (!watch_layout_gen) watch_layout_gen = 1;
    if (!read_layout_global) __atomic_store_n( &read_layout_global, watch_layout_gen, __ATOMIC_RELEASE );
    epoch->region_address = (UINT_PTR)region;
    epoch->global_address = (UINT_PTR)&read_layout_global;
    epoch->sequence = max( *region, read_layout_global );
}

/* Bound the protection walk to the bytes the GPU consumer will actually read.
 * The ordinary memory query handles server-managed sections and ranges spanning views. */
NTSTATUS gameos_query_readable_ranges( struct gameos_read_range *ranges, ULONG count,
        struct gameos_read_epoch *epochs, BOOL stage )
{
    struct
    {
        UINT_PTR view_start, view_end, readable_start, readable_end;
    } cache[2] = {{0}};
    ULONG i, current = 0;
    sigset_t sigset;
    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (epochs) memset( epochs, 0, (SIZE_T)count * sizeof(*epochs) );
    for (i = 0; i < count; ++i)
    {
        struct gameos_read_epoch *epoch = epochs ? &epochs[i] : NULL;
        UINT_PTR address = ranges[i].address, end, page, prefix_end = 0;
        BOOL hole = FALSE;
        ranges[i].readable = ~(UINT64)0;
        if (address != ranges[i].address || address > ~(UINT_PTR)0 - page_mask
                || ranges[i].size > ~(UINT_PTR)0 - address - page_mask) continue;
        if (!ranges[i].size) { ranges[i].readable = 0; continue; }
        end = address + ranges[i].size;
        page = address & ~page_mask;
        /* Nearby consumers often share a view and page protections. Keep
         * only the readable prefix proved under this lock acquisition. */
        if (address < cache[current].view_start || end > cache[current].view_end)
        {
            current ^= 1;
            if (address < cache[current].view_start || end > cache[current].view_end)
            {
                const struct file_view *view = find_view( (void *)address, ranges[i].size );

                /* An unallocated first byte cannot identify a reservation.
                 * Do not follow such a descriptor into another mapping. */
                if (!view && stage && !find_view( (void *)address, 1 ))
                {
                    ranges[i].readable = 0;
                    if (epoch) gameos_read_layout_epoch( epoch, address, address + 1, FALSE );
                    continue;
                }
                if (!view || (view->protect & SEC_RESERVE)) continue;
                cache[current].view_start = (UINT_PTR)view->base;
                cache[current].view_end = (UINT_PTR)view->base + view->size;
                cache[current].readable_start = cache[current].readable_end = 0;
            }
        }
        if (page >= cache[current].readable_start && page <= cache[current].readable_end)
            page = cache[current].readable_end;
        else cache[current].readable_start = page;
        while (page < end)
        {
            BYTE vprot;
            SIZE_T run = get_vprot_range_size( (char *)page, (end + page_mask - page) & ~page_mask,
                    VPROT_COMMITTED | VPROT_GUARD | VPROT_READ | VPROT_WRITE | VPROT_WRITECOPY, &vprot );
            if (!(vprot & VPROT_COMMITTED) || (vprot & VPROT_GUARD)
                    || !(vprot & (VPROT_READ | VPROT_WRITE | VPROT_WRITECOPY)))
            {
                if (!stage || !epoch) break;
                if (!hole) prefix_end = page;
                hole = TRUE;
            }
            else if (hole)
            {
                /* A staged prefix is reusable only when the rest is
                 * entirely inaccessible. Leave scattered reads unproved. */
                epoch = NULL;
                break;
            }
            page += run;
        }
        if (hole) page = prefix_end;
        cache[current].readable_end = page;
        ranges[i].readable = page <= address ? 0 : min( page, end ) - address;
        if (epoch) gameos_read_layout_epoch( epoch, address, end, !stage && ranges[i].readable == ranges[i].size );
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return STATUS_SUCCESS;
}

/* Async write watch follows the underlying PTE. A Windows private view
 * whose pages have never been replaced by GameOS physical mappings has no
 * other writable VA for those pages. Section views can be mapped elsewhere. */
static BOOL gameos_private_watch_view( const struct file_view *view )
{
    return is_view_valloc( view ) && !(view->protect & VPROT_SYSTEM) && !view->has_phys_frames;
}

#if defined(__linux__) && defined(__x86_64__)
/* A batch of completed images can replace many MiB of guest memory under
 * the VM lock. Stream complete cache lines without fetching their old
 * contents, and finish the stores before publishing the write watches. */
static void __attribute__((target("avx2"))) stream_readback( BYTE *dst, const BYTE *src, SIZE_T size )
{
    SIZE_T i;

    for (i = 0; i < size; i += 128)
    {
        __m256i a, b, c, d;

        if (size - i > 2048)
        {
            _mm_prefetch( (const char *)src + i + 2048, _MM_HINT_T0 );
            _mm_prefetch( (const char *)src + i + 2112, _MM_HINT_T0 );
        }
        a = _mm256_loadu_si256( (const __m256i *)(src + i) );
        b = _mm256_loadu_si256( (const __m256i *)(src + i + 32) );
        c = _mm256_loadu_si256( (const __m256i *)(src + i + 64) );
        d = _mm256_loadu_si256( (const __m256i *)(src + i + 96) );
        _mm256_stream_si256( (__m256i *)(dst + i), a );
        _mm256_stream_si256( (__m256i *)(dst + i + 32), b );
        _mm256_stream_si256( (__m256i *)(dst + i + 64), c );
        _mm256_stream_si256( (__m256i *)(dst + i + 96), d );
    }
    _mm_sfence();
}
#endif

/* Checking a generation in the graphics worker and then writing through
 * the VA leaves a window for a decommit or a same-address replacement.
 * Recompute the stamp from the destination under the VM lock. Never read
 * through the counter pointers supplied by the caller. */
NTSTATUS gameos_publish_readback( const struct gameos_readback *copy )
{
    struct gameos_readback c = *copy;
    struct gameos_read_epoch epoch = {0};
    UINT64 size, offset;
    struct file_view *view;
    void *dst = (void *)(UINT_PTR)c.address;
    const void *src = (const void *)(UINT_PTR)c.source;
    BOOL watched = FALSE;
    NTSTATUS status = STATUS_INVALID_USER_BUFFER;
    sigset_t sigset;

    if (!c.rows || !c.row_bytes || c.row_bytes > c.pitch || c.reserved || !c.epoch.sequence)
        return STATUS_INVALID_PARAMETER;
    size = (UINT64)(c.rows - 1) * c.pitch + c.row_bytes;
    if (!dst || !src || c.address > ~(UINT_PTR)0 - host_page_mask || c.source != (UINT_PTR)src
            || size > ~(UINT_PTR)0 - host_page_mask - c.address || size > ~(UINT_PTR)0 - c.source
            || (c.source < c.address + size && c.address < c.source + size)
            || size > (2u << READ_LAYOUT_REGION_SHIFT))
        return STATUS_INVALID_PARAMETER;
    if (!virtual_check_buffer_for_read( src, size )) return STATUS_INVALID_USER_BUFFER;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    gameos_read_layout_epoch( &epoch, c.address, c.address + size, TRUE );
    if (epoch.sequence != c.epoch.sequence || epoch.region_address != c.epoch.region_address
            || epoch.global_address != c.epoch.global_address)
        status = STATUS_RETRY;
    else if ((view = find_view( dst, size )) && gameos_private_watch_view( view )
            && !(view->protect & VPROT_PHYSICAL) && !(status = check_write_access( dst, size, &watched )))
    {
        if (c.pitch == c.row_bytes)
        {
#if defined(__linux__) && defined(__x86_64__)
            if (size >= 32768 && !(size & 127) && !(c.address & 63)
                    && user_shared_data->ProcessorFeatures[PF_AVX2_INSTRUCTIONS_AVAILABLE]
                    && (user_shared_data->XState.EnabledFeatures & XSTATE_MASK_AVX))
                stream_readback( dst, src, size );
            else
#endif
                memcpy( dst, src, size );
        }
        else
            for (offset = 0; offset < size; offset += c.pitch)
                memcpy( (char *)dst + offset, (const char *)src + offset, c.row_bytes );
        if (watched) update_write_watches( dst, size, size );
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}

static void private_watch_layout_epoch( struct gameos_read_epoch *epoch, UINT_PTR start, UINT_PTR end )
{
    unsigned int i, slot = private_watch_count;
    UINT64 *sequence;

    gameos_read_layout_epoch( epoch, start, end, FALSE );
    if (epoch->sequence) return;
    if (!watch_layout_gen) watch_layout_gen = 1;
    for (i = 0; i < private_watch_count; ++i)
    {
        if (private_watch_ranges[i].start == start && private_watch_ranges[i].end == end)
        {
            slot = i;
            break;
        }
        if (!private_watch_ranges[i].end) slot = i;
    }
    /* Recycling a slot also invalidates the previous range. The journal
     * can still establish that its mapping did not actually change. */
    if (i == private_watch_count)
    {
        if (slot == ARRAY_SIZE(private_watch_ranges)) slot = private_watch_next++ % ARRAY_SIZE(private_watch_ranges);
        else if (slot == private_watch_count) ++private_watch_count;
        private_watch_ranges[slot].start = start;
        private_watch_ranges[slot].end = end;
        __atomic_store_n( &private_watch_ranges[slot].sequence, ++private_watch_sequence, __ATOMIC_RELEASE );
    }
    sequence = &private_watch_ranges[slot].sequence;
    epoch->region_address = epoch->global_address = (UINT_PTR)sequence;
    epoch->sequence = *sequence;
}

/* Most GPU buffers occupy one committed extent. Check a batch under one
 * virtual_mutex acquisition. Mixed views and protections use the ordinary
 * VirtualQuery path in the caller, including server-owned SEC_RESERVE ranges. */
NTSTATUS gameos_query_watch_allocations( struct gameos_watch_range *ranges, ULONG count, ULONG query,
        struct gameos_private_watch_epoch *epochs )
{
    BOOL classify = query != GAMEOS_QUERY_WATCH_ALLOCATIONS;
    sigset_t sigset;
    ULONG i;

    if (!use_kernel_writewatch) return STATUS_NOT_SUPPORTED;
    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    for (i = 0; i < count; ++i)
    {
        struct gameos_private_watch_epoch *epoch = epochs ? &epochs[i] : NULL;
        UINT64 generation = epoch ? epoch->generation : 0;
        UINT64 previous_base = generation ? ranges[i].allocation_base : 0;
        struct file_view *view;
        BYTE vprot;
        char *base = (char *)(UINT_PTR)ranges[i].address;
        SIZE_T size = ROUND_SIZE( base, ranges[i].size, page_mask );

        if (epoch) *epoch = (struct gameos_private_watch_epoch){0};
        ranges[i].allocation_base = 0;
        base = ROUND_ADDR( base, page_mask );
        if (!size || !(view = find_view( base, size ))) continue;
        if (query == GAMEOS_QUERY_PRIVATE_WATCH
                && (!gameos_private_watch_view( view ) || !view->gameos_write_watch)) continue;
        if ((view->protect & SEC_RESERVE) || (!classify && !(view->protect & VPROT_WRITEWATCH))) continue;
        if (get_vprot_range_size( base, size, ~VPROT_WRITEWATCH, &vprot ) != size) continue;
        if (classify && (!(vprot & VPROT_COMMITTED) || (vprot & VPROT_GUARD)
                || !(vprot & (VPROT_READ | VPROT_WRITE | VPROT_WRITECOPY | VPROT_EXEC))))
            ranges[i].allocation_base = GAMEOS_WATCH_INACCESSIBLE;
        else if ((view->protect & VPROT_WRITEWATCH) && (vprot & VPROT_COMMITTED)
                && !(vprot & VPROT_GUARD) && (vprot & (VPROT_READ | VPROT_WRITE | VPROT_WRITECOPY)))
        {
            ranges[i].allocation_base = (UINT_PTR)view->base;
            if (epoch)
            {
                const struct gameos_watch_span span = {(UINT_PTR)base, (UINT_PTR)base + size};

                private_watch_layout_epoch( &epoch->layout, span.start, span.end );
                epoch->generation = watch_layout_gen;
                epoch->unchanged = previous_base == ranges[i].allocation_base
                        && watch_plan_current( generation, span.start, span.end, NULL, 0, &span, 1 );
            }
        }
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return STATUS_SUCCESS;
}

static BOOL watch_layout_buckets_current( UINT64 gen, UINT64 first_page, UINT64 end_page )
{
    UINT64 first, last;

    if (!watch_layout_bucket_start || gen < watch_layout_bucket_start
            || gen < watch_layout_bucket_global) return FALSE;
    if (first_page >= end_page) return TRUE;

    first = first_page >> WATCH_LAYOUT_BUCKET_SHIFT;
    last = (end_page - 1) >> WATCH_LAYOUT_BUCKET_SHIFT;
    if (last - first >= WATCH_LAYOUT_BUCKET_LIMIT) return FALSE;
    while (first <= last)
    {
        if (watch_layout_buckets[first % WATCH_LAYOUT_BUCKET_COUNT] > gen) return FALSE;
        ++first;
    }
    return TRUE;
}

static BOOL watch_plan_current( UINT64 gen, UINT64 first_page, UINT64 end_page,
        const struct gameos_watch_sliced_range *ranges, ULONG count,
        const struct gameos_watch_span *spans, ULONG span_count )
{
    unsigned int overlapping_changes = 0;

    if (!gen || gen > watch_layout_gen) return FALSE;
    if (watch_layout_gen - gen > 4 && watch_layout_buckets_current( gen, first_page, end_page )) return TRUE;
    if (watch_layout_gen - gen > ARRAY_SIZE(watch_layout_changes)) return FALSE;
    while (gen != watch_layout_gen)
    {
        unsigned int slot = ++gen % ARRAY_SIZE(watch_layout_changes);
        UINT_PTR start = watch_layout_changes[slot].start, end = watch_layout_changes[slot].end;
        ULONG i;

        if (start >= end_page || end <= first_page) continue;
        if (span_count)
        {
            ULONG lo = 0, hi = span_count;

            while (lo < hi)
            {
                ULONG mid = lo + (hi - lo) / 2;

                if (spans[mid].end <= start) lo = mid + 1;
                else hi = mid;
            }
            if (lo < span_count && spans[lo].start < end) return FALSE;
            continue;
        }
        /* Bound the cost of checking disjoint spans within the envelope. */
        if (++overlapping_changes > 4) return FALSE;
        for (i = 0; i < count; ++i)
        {
            const struct gameos_watch_sliced_range *range = &ranges[i];
            UINT_PTR address = range->address;

            if (!range->size || address != range->address || address > ~(UINT_PTR)0 - page_mask
                    || range->size > ~(UINT_PTR)0 - address - page_mask) continue;
            if ((address & ~page_mask) < end && ((address + range->size + page_mask) & ~page_mask) > start)
                return FALSE;
        }
    }
    return TRUE;
}

static ULONG classify_memory_slices( struct gameos_watch_sliced_range *ranges, ULONG count,
        struct gameos_watch_slice *slices, ULONG capacity, UINT64 *first_page, UINT64 *end_page,
        struct gameos_read_epoch *epochs )
{
    const BYTE access = VPROT_READ | VPROT_WRITE | VPROT_WRITECOPY | VPROT_EXEC;
    const BYTE mask = VPROT_COMMITTED | VPROT_GUARD | access;
    ULONG i, used = 0;

    *first_page = ~(UINT64)0;
    *end_page = 0;
    for (i = 0; i < count; ++i)
    {
        struct gameos_watch_sliced_range *range = &ranges[i];
        UINT_PTR address = range->address, cur, end;
        const ULONG first = used;

        range->first = first;
        range->count = ~0u;
        if (epochs)
        {
            epochs[i].sequence = 0;
            if (range->size > (1u << READ_LAYOUT_REGION_SHIFT)) continue;
        }
        if (!range->size || address != range->address || address > ~(UINT_PTR)0 - page_mask
                || range->size > ~(UINT_PTR)0 - address - page_mask) continue;
        cur = address & ~page_mask;
        end = (address + range->size + page_mask) & ~page_mask;
        *first_page = min(*first_page, cur);
        *end_page = max(*end_page, end);
        while (cur < end)
        {
            const struct file_view *view = find_view( (void *)cur, page_size );
            UINT_PTR view_end, next;

            if (!view || (view->protect & SEC_RESERVE)) break;
            view_end = min( (UINT_PTR)view->base + view->size, end );
            for (; cur < view_end; cur = next)
            {
                BYTE vprot;

                next = cur + get_vprot_range_size( (char *)cur, view_end - cur, mask, &vprot );
                if (!(vprot & VPROT_COMMITTED) || (vprot & VPROT_GUARD) || !(vprot & access)) continue;
                if (!epochs && !(view->protect & VPROT_WRITEWATCH)) goto incomplete;

                if (used != first && slices[used - 1].end == cur
                        && slices[used - 1].allocation_base == (UINT_PTR)view->base)
                    slices[used - 1].end = next;
                else if (used < capacity)
                    slices[used++] = (struct gameos_watch_slice){cur, next, (UINT_PTR)view->base};
                else
                    goto incomplete;
            }
        }
        if (cur == end)
        {
            if (epochs) gameos_read_layout_epoch( &epochs[i], address, address + range->size, FALSE );
            range->count = used - first;
            continue;
        }
incomplete:
        used = first;
    }
    return used;
}

/* A scan needs all accessible pages, including those without write-watch.
 * Classify them and sample their layout under the same lock. */
NTSTATUS gameos_query_scan_slices( struct gameos_watch_sliced_range *ranges, ULONG count,
        struct gameos_read_epoch *epochs, struct gameos_watch_slice *slices, ULONG capacity )
{
    UINT64 first_page, end_page;
    sigset_t sigset;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    classify_memory_slices( ranges, count, slices, capacity, &first_page, &end_page, epochs );
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return STATUS_SUCCESS;
}

NTSTATUS gameos_query_watch_slices( struct gameos_watch_sliced_range *ranges, ULONG count,
        struct gameos_watch_slice *slices, ULONG capacity, struct gameos_watch_plan *plan,
        const struct gameos_watch_span *spans, ULONG span_count )
{
    UINT64 first_page, end_page;
    sigset_t sigset;

    if (!use_kernel_writewatch) return STATUS_NOT_SUPPORTED;
    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!watch_layout_gen) watch_layout_gen = 1;
    if (!plan || !watch_plan_current( plan->validated_generation, plan->first_page, plan->end_page,
            ranges, count, spans, span_count ))
    {
        classify_memory_slices( ranges, count, slices, capacity, &first_page, &end_page, NULL );
        if (plan)
        {
            plan->first_page = first_page;
            plan->end_page = end_page;
            plan->classified_generation = watch_layout_gen;
        }
    }
    if (plan) plan->validated_generation = watch_layout_gen;
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return STATUS_SUCCESS;
}

NTSTATUS gameos_query_grouped_watch_plan( struct gameos_watch_plan *plan, ULONG count,
        struct gameos_watch_slice *slices, struct gameos_watch_group *groups )
{
    struct gameos_watch_sliced_range classified[GAMEOS_WATCH_GROUP_SIZE];
    struct gameos_watch_slice scratch[3 * GAMEOS_WATCH_GROUP_SIZE];
    sigset_t sigset;
    ULONG i;

    if (!use_kernel_writewatch) return STATUS_NOT_SUPPORTED;
    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    if (!watch_layout_gen) watch_layout_gen = 1;
    if (!watch_layout_bucket_start) watch_layout_bucket_start = watch_layout_gen;
    if (plan->validated_generation != watch_layout_gen)
    {
        for (i = 0; i < count; i += GAMEOS_WATCH_GROUP_SIZE, ++groups)
        {
            struct gameos_watch_sliced_range *ranges = plan->ranges + i;
            ULONG n = min(count - i, GAMEOS_WATCH_GROUP_SIZE), offset = 3 * i, used, j;
            BOOL changed;

            if (!watch_plan_current( groups->validated_generation, groups->first_page, groups->end_page,
                    ranges, n, NULL, 0 ))
            {
                memcpy( classified, ranges, n * sizeof(*classified) );
                used = classify_memory_slices( classified, n, scratch, 3 * n, &groups->first_page, &groups->end_page, NULL );
                /* A protection change may leave the readable slices intact.
                 * Retain the caller's prepared entries when that happens. */
                changed = !groups->validated_generation || used != groups->slice_count
                        || memcmp( slices + offset, scratch, used * sizeof(*scratch) );
                for (j = 0; j < n; ++j)
                {
                    ULONG first = offset + classified[j].first, available = classified[j].count;

                    if (ranges[j].first != first || ranges[j].count != available) changed = TRUE;
                    ranges[j].first = first;
                    ranges[j].count = available;
                }
                if (changed)
                {
                    memcpy( slices + offset, scratch, used * sizeof(*scratch) );
                    groups->slice_count = used;
                    groups->changed = 1;
                    plan->classified_generation = watch_layout_gen;
                }
            }
            groups->validated_generation = watch_layout_gen;
        }
        plan->validated_generation = watch_layout_gen;
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return STATUS_SUCCESS;
}

struct gameos_watch_probe
{
    UINT32 count;
    UINT64 pages[4];
};

#ifdef USE_UFFD_WRITEWATCH
static void gameos_probe_dirty_pages( const struct gameos_watch_interval *iv,
        const struct page_region *regions, int count, BOOL written_only, struct gameos_watch_probe *probe )
{
    UINT64 covered = iv->start;
    UINT32 pages = 0;
    int i;

    for (i = 0; i < count && regions[i].start < iv->end; ++i)
    {
        UINT64 start = max( covered, regions[i].start ), end = min( iv->end, regions[i].end );

        if (!written_only && start != covered) return;
        if (regions[i].categories & PAGE_IS_WRITTEN)
        {
            if ((end - start) / page_size > ARRAY_SIZE(probe->pages) - pages) return;
            for (; start < end; start += page_size) probe->pages[pages++] = start;
        }
        covered = end;
        if (covered == iv->end) break;
    }
    if (written_only || covered == iv->end) probe->count = pages;
}
#endif

/* Probe separated watches together without resetting any PTEs in the gaps.
 * Nearby intervals in one reservation can use the written-only query.
 * Across reservations, only a fully covered clean
 * WPALLOWED interval can skip the exact reset. */
static void gameos_probe_watches( const struct gameos_watch_batch *batch,
        ULONG first, ULONG min_intervals, const UINT_PTR *allocations, BOOL probe_writes,
        struct gameos_watch_probe *probes )
{
#ifdef USE_UFFD_WRITEWATCH
    struct page_region regions[512];
    struct pm_scan_arg arg = {.size = sizeof(arg), .vec = (UINT_PTR)regions, .vec_len = ARRAY_SIZE(regions)};
    ULONG i, j;

    for (i = first; i < batch->requested; i = j)
    {
        UINT64 start = batch->intervals[i].start;
        BOOL short_span = TRUE;
        int count, p = 0;
        ULONG k;

        j = i + 1;
        if (!allocations[i]) continue;
        while (j < batch->requested && allocations[j])
        {
            const struct gameos_watch_interval *iv = &batch->intervals[j];
            UINT64 prev_end = batch->intervals[j - 1].end;
            BOOL same_allocation = allocations[j] == allocations[j - 1];
            BOOL checked = short_span && same_allocation;

            if (iv->start < prev_end || iv->start - prev_end > (2 * 1024 * 1024)
                    || iv->end - start > (32 * 1024 * 1024)) break;
            short_span = checked;
            ++j;
        }
        if (j - i < min_intervals) continue;
        arg.start = start;
        arg.end = batch->intervals[j - 1].end;
        arg.flags = short_span ? PM_SCAN_CHECK_WPASYNC : 0;
        arg.category_mask = short_span ? PAGE_IS_WRITTEN : PAGE_IS_WPALLOWED;
        arg.return_mask = short_span ? PAGE_IS_WRITTEN : PAGE_IS_WPALLOWED | PAGE_IS_WRITTEN;
        count = ioctl( pagemap_fd, PAGEMAP_SCAN, &arg );
        if (count < 0 || (short_span && arg.walk_end != arg.end)) continue;
        for (k = i; k < j; ++k)
        {
            const struct gameos_watch_interval *iv = &batch->intervals[k];

            while (p < count && regions[p].end <= iv->start) ++p;
            if (short_span ? p == count || regions[p].start >= iv->end
                    : p < count && regions[p].categories == PAGE_IS_WPALLOWED
                    && regions[p].start <= iv->start && regions[p].end >= iv->end)
                probes[k].count = 0;
            else if (probe_writes)
                gameos_probe_dirty_pages( iv, regions + p, count - p, short_span, &probes[k] );
        }
    }
#endif
}

/* A range may bypass the PTE walk only after a normal clean query made
 * with every physical tile already protected. The ordinary view check
 * still runs. Every write, alias change or remap invalidates the old
 * generation before writable access resumes. Rearming assigns a strictly
 * newer serial, including when exactly the same PFN returns at this VA. */
struct watch_span
{
    UINT64 start, end, through;
    UINT32 busy, last_use, clean, cooldown, count;
    UINT32 *frames;
};

#define SPAN_WAYS 4
static struct watch_span short_spans[16384], medium_spans[2048], long_spans[128];
static UINT32 short_frames[16384][32], medium_frames[2048][256], long_frames[128][4096];
static UINT32 span_pass;
static UINT64 *mirror_frame_locked( UINT_PTR addr, unsigned int *budget );

static inline void release_watch_span( struct watch_span *span )
{
    __atomic_store_n( &span->busy, 0, __ATOMIC_RELEASE );
}

/* Slots are bounded, process-owned, and claimed until the query completes.
 * Contention and table limits always fall back to the original collector. */
static struct watch_span *claim_watch_span( const struct gameos_watch_interval *iv, BOOL find_only )
{
    UINT64 hash = ((iv->start >> 12) * 0x9e3779b97f4a7c15ull) ^ ((iv->end >> 12) * 0xbf58476d1ce4e5b9ull);
    UINT64 n = ((iv->end - 1) >> 16) - (iv->start >> 16) + 1;
    struct watch_span *table, *slot = NULL;
    UINT32 i, first, size, best = ~0u, pass = __atomic_load_n( &span_pass, __ATOMIC_RELAXED );

    if (n <= ARRAY_SIZE(short_frames[0]))
    {
        table = short_spans;
        size = ARRAY_SIZE(short_spans);
    }
    else if (n <= ARRAY_SIZE(medium_frames[0]))
    {
        table = medium_spans;
        size = ARRAY_SIZE(medium_spans);
    }
    else if (n <= ARRAY_SIZE(long_frames[0]))
    {
        table = long_spans;
        size = ARRAY_SIZE(long_spans);
    }
    else return NULL;

    first = ((hash ^ (hash >> 32)) % (size / SPAN_WAYS)) * SPAN_WAYS;
    for (i = first; i < first + SPAN_WAYS; ++i)
    {
        struct watch_span *s = &table[i];
        unsigned int rank;

        if (__atomic_exchange_n( &s->busy, 1, __ATOMIC_ACQUIRE )) continue;
        if (s->start == iv->start && s->end == iv->end)
        {
            if (slot) release_watch_span( slot );
            s->last_use = pass;
            return s;
        }

        /* Prefer unused slots, then intervals not seen in recent batches. */
        rank = !s->end ? 0 : (pass - s->last_use > 96 ? 1 : 2 + !!s->through);
        if (!find_only && rank < best)
        {
            if (slot) release_watch_span( slot );
            slot = s;
            best = rank;
        }
        else release_watch_span( s );
    }
    if (!slot) return NULL;
    slot->start = iv->start;
    slot->end = iv->end;
    slot->count = n;
    slot->last_use = pass;
    slot->through = slot->clean = slot->cooldown = 0;
    i = slot - table;
    if (table == short_spans) slot->frames = short_frames[i];
    else if (table == medium_spans) slot->frames = medium_frames[i];
    else slot->frames = long_frames[i];
    return slot;
}

static BOOL watch_span_current( struct watch_span *s )
{
    UINT32 i;

    if (!s->clean || !s->through) return FALSE;
    for (i = 0; i < s->count; ++i)
    {
        if (__atomic_load_n( &mirror_generations[s->frames[i]], __ATOMIC_ACQUIRE ) > s->through)
        {
            s->through = s->clean = 0;
            s->cooldown = 32;
            return FALSE;
        }
    }
    return TRUE;
}

/* Protection can take the mmap writer lock. Only request new protection
 * after joining the parallel readers, with bounds on both new frames and
 * candidates. A subsequent real clean scan is required even if every
 * frame was protected: writes can precede the last alias being armed. */
NTSTATUS gameos_prime_watch_spans( const struct gameos_watch_interval *iv, ULONG count )
{
    static unsigned int cursor;
    unsigned int pos, i, j, budget = 32, attempts = 0, visits = 0;
    sigset_t sigset;

    if (!count || !iv || count > 1000000) return STATUS_INVALID_PARAMETER;
    if (!__atomic_load_n( &mirrors_enabled, __ATOMIC_ACQUIRE )
            || __atomic_load_n( &watch_views_disabled, __ATOMIC_ACQUIRE )) return STATUS_NOT_SUPPORTED;
    if (process_exiting || pthread_sigmask( SIG_BLOCK, &server_block_set, &sigset )) return STATUS_RETRY;
    if (pthread_mutex_trylock( &virtual_mutex ))
    {
        pthread_sigmask( SIG_SETMASK, &sigset, NULL );
        return STATUS_RETRY;
    }
    if (!phys_pool.va_map || phys_pool.file_backed || phys_pool.va_map_overflow
            || phys_pool.frame_size != GAMEOS_PHYS_PAGE_SIZE || phys_pool.writes) goto done;

    __atomic_add_fetch( &span_pass, 1, __ATOMIC_RELAXED );
    pos = cursor % count;
    for (i = 0; i < min(count, 448u) && budget && attempts < 32 && visits < 4096; ++i)
    {
        const struct gameos_watch_interval *item = &iv[pos];
        struct watch_span *s;

        if (++pos == count) pos = 0;
        if (item->count || item->end <= item->start || ((item->start | item->end) & page_mask)
                || !(s = claim_watch_span( item, TRUE ))) continue;
        if (!s->through && !s->cooldown && s->clean >= 16)
        {
            ++attempts;
            for (j = 0; j < s->count; ++j)
            {
                UINT64 *tag = mirror_frame_locked( (s->start & ~65535ull) + j * 65536ull, &budget );
                ++visits;
                if (!tag) break;
                s->frames[j] = tag - mirror_generations;
            }
            if (j == s->count)
            {
                s->through = mirror_serial;
                s->clean = 0;
            }
            else if (budget) s->cooldown = 128;
        }
        release_watch_span( s );
    }
    cursor = pos;
done:
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return STATUS_SUCCESS;
}

/* Consume exactly the requested ranges, preserving all write watches in the gaps.
 * A full result resumes after its last page. Later intervals remain untouched.
 * Validate against cached view extents or the view tree under virtual_mutex.
 * The kernel scans run outside the lock so several threads can collect disjoint
 * batches at once. A view changed in between can only make its scan fail or
 * report pages the caller rereads. */
NTSTATUS gameos_collect_write_watch( struct gameos_watch_batch *batch, BOOL physical, BOOL probe_writes )
{
    ULONG i, used = 0, requested = batch->requested;
    BOOL valid[ARRAY_SIZE(batch->intervals)];
    struct watch_span *spans[ARRAY_SIZE(batch->intervals)];
    BOOL check_spans;
    struct gameos_watch_probe probes[ARRAY_SIZE(batch->intervals)];
    BOOL failed_scan = FALSE;
    UINT_PTR allocations[ARRAY_SIZE(batch->intervals)];
    ULONG clean = 0, retained = 0;
    const struct file_view *view = NULL;
    sigset_t sigset;
    batch->completed = 0;
    if (!use_kernel_writewatch || enable_write_exceptions || sizeof(void *) != sizeof(UINT64)
            || host_page_size != 4096) return STATUS_NOT_SUPPORTED;
    if (requested > ARRAY_SIZE(batch->intervals)) return STATUS_INVALID_PARAMETER;

    /* A reader taking the physical journal's first snapshot and an unlocked
     * collector must never both miss each other. Register before testing the
     * gate, ordered against its close and batch-count check in the reader.
     * Physical collections retain their original validation and publication. */
    if (!physical && !__atomic_load_n( &watch_views_disabled, __ATOMIC_RELAXED ))
    {
        __atomic_add_fetch( &phys_watch_batches, 1, __ATOMIC_SEQ_CST );
        if (!__atomic_load_n( &watch_views_disabled, __ATOMIC_SEQ_CST ))
        {
            for (i = 0; i < requested; ++i)
            {
                if (!(allocations[i] = lookup_watch_view( &batch->intervals[i] ))) break;
                valid[i] = TRUE;
                probes[i].count = ~0u;
            }
            if (i == requested) goto validated;
        }
        __atomic_sub_fetch( &phys_watch_batches, 1, __ATOMIC_RELEASE );
    }
    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    __atomic_add_fetch( &phys_watch_batches, 1, __ATOMIC_RELAXED );
    for (i = 0; i < requested; ++i)
    {
        const struct gameos_watch_interval *iv = &batch->intervals[i];
        const void *base = (void *)(UINT_PTR)iv->start;
        SIZE_T size = iv->end - iv->start;

        valid[i] = FALSE;
        allocations[i] = 0;
        probes[i].count = ~0u;
        if (iv->end <= iv->start || ((iv->start | iv->end) & page_mask)) continue;
        if (!view || iv->start < (UINT_PTR)view->base || iv->end > (UINT_PTR)view->base + view->size)
            view = find_view( base, size );
        if (view)
        {
            valid[i] = !!(view->protect & VPROT_WRITEWATCH);
            if (valid[i])
            {
                allocations[i] = (UINT_PTR)view->base;
                if (!physical && !watch_views_disabled) remember_watch_view( view, iv->start );
            }
        }
        else valid[i] = is_write_watch_range( base, size );
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
validated:
    check_spans = !physical && __atomic_load_n( &mirrors_enabled, __ATOMIC_ACQUIRE )
            && !__atomic_load_n( &watch_views_disabled, __ATOMIC_ACQUIRE );
    if (check_spans)
    {
        for (i = 0; i < requested; ++i)
        {
            struct watch_span *s = spans[i] = allocations[i] ? claim_watch_span( &batch->intervals[i], FALSE ) : NULL;
            if (s && watch_span_current( s ))
            {
                allocations[i] = 0; /* Also exclude it from the read-only group probe. */
                probes[i].count = 0;
            }
        }
    }
    /* For clean-only probing (!probe_writes), dirty intervals still fall through to
     * exact kernel_get_write_watches(..., TRUE) resets, so probing from i=0 never leaves
     * stale dirty PTEs while collapsing clean intervals into a few read-only probes. */
    if (!probe_writes && requested >= 2)
        gameos_probe_watches( batch, 0, 2, allocations, FALSE, probes );
    for (i = 0; i < requested && used < ARRAY_SIZE(batch->pages); ++i)
    {
        struct gameos_watch_interval *iv = &batch->intervals[i];
        void *base = (void *)(UINT_PTR)iv->start;
        SIZE_T size = iv->end - iv->start;
        ULONG_PTR count = ARRAY_SIZE(batch->pages) - used;

        /* For probe_writes, sample with exact resets first so old dirty PTEs do not
         * keep the collector in read-only mode on a stream of large writes. */
        if (probe_writes && i == 2)
        {
            if (!batch->intervals[0].count || !batch->intervals[1].count)
                gameos_probe_watches( batch, i, physical ? 2 : 3, allocations, FALSE, probes );
            else if (max( batch->intervals[0].count, batch->intervals[1].count )
                    <= ARRAY_SIZE(probes[i].pages))
                gameos_probe_watches( batch, i, 4, allocations, TRUE, probes );
        }
        iv->first = used;
        if (probes[i].count < count)
        {
            iv->count = probes[i].count;
            if (iv->count)
            {
                memcpy( batch->pages + used, probes[i].pages, iv->count * sizeof(*batch->pages) );
                used += iv->count;
                ++retained;
            }
            else ++clean;
        }
        else if (!valid[i]) iv->count = ~0u;
        else if (kernel_get_write_watches( base, size, (void **)&batch->pages[used], &count, TRUE ))
        {
            iv->count = ~0u;
            failed_scan = TRUE;
        }
        else
        {
            iv->count = count;
            used += count;
        }
    }
    batch->completed = i;
    if (check_spans)
    {
        for (i = 0; i < requested; ++i)
        {
            struct watch_span *s = spans[i];
            if (!s) continue;
            if (s->cooldown) --s->cooldown;
            if (i >= batch->completed || batch->intervals[i].count)
                s->through = s->clean = 0;
            else if (s->clean < 16) ++s->clean;
            release_watch_span( s );
        }
    }
    if (clean) TRACE( "Kept %u of %u watches armed after a covering probe.\n", clean, i );
    if (retained) TRACE( "Recorded %u dirty intervals without resetting their watches.\n", retained );
    /* Clean batches have nothing to publish. A failed reset can have
     * consumed writes, so it still needs the conservative journal path. */
    if ((used || failed_scan) && __atomic_load_n( &phys_pool.writes, __ATOMIC_ACQUIRE ))
    {
        server_enter_uninterrupted_section( &virtual_mutex, &sigset );
        for (i = 0; i < batch->completed; ++i)
        {
            const struct gameos_watch_interval *iv = &batch->intervals[i];
            if (valid[i]) phys_note_watch_results_locked( (void *)(UINT_PTR)iv->start, iv->end - iv->start,
                    (void *const *)&batch->pages[iv->first], iv->count, iv->count == ~0u );
        }
        server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    }
    __atomic_sub_fetch( &phys_watch_batches, 1, __ATOMIC_RELEASE );
    return STATUS_SUCCESS;
}

/* Arm an unleased native frame only if the reverse map accounts for every
 * ordinary alias. No allocation, destructive watch query, or lock wait in
 * the upload path. Any unsupported state falls back to the full checksum. */
static UINT64 *mirror_frame_locked( UINT_PTR addr, unsigned int *budget )
{
    struct phys_va_entry *entry, *aliases[4];
    UINT64 key, *generation;
    UINT32 i, j, count = 0, frame;
    BOOL protected[ARRAY_SIZE(aliases)];

    entry = phys_va_slot_locked( (addr & ~65535ull) >> page_shift );
    if (!entry || !entry->key || entry->valid_pages != 0xffff || (entry->pfn & 15)) return NULL;
    frame = entry->pfn / 16;
    if (!frame || frame >= phys_pool.total_pages || phys_frame_pinned_locked( frame )
            || !(phys_pool.bitmap[frame >> 6] & (1ull << (frame & 63)))) return NULL;
    generation = &mirror_generations[frame];
    if (*generation && *generation != ~0ull) return generation;
    if (!*budget || mirror_serial == ~0ull - 1) return NULL;
    for (key = phys_pool.alias_heads[frame]; key; key = entry->next_alias)
    {
        UINT_PTR va = key << page_shift;
        UINT_PTR region = va >> 21;

        if (count == ARRAY_SIZE(aliases) || !(entry = phys_va_slot_locked( key ))
                || !entry->key || entry->valid_pages != 0xffff || entry->pfn != frame * 16) return NULL;
        protected[count] = TRUE;
        for (j = 0; j < 16; ++j)
        {
            BYTE prot = get_page_vprot( (void *)(va + j * 4096) );
            if ((prot & ~VPROT_WRITEWATCH) != MIRROR_ACCESS) return NULL;
            if (!(prot & VPROT_WRITEWATCH)) protected[count] = FALSE;
        }
        aliases[count++] = entry;
        __atomic_fetch_or( &mirror_regions[(region >> 6) % ARRAY_SIZE(mirror_regions)],
                1ull << (region & 63), __ATOMIC_SEQ_CST );
    }
    if (!count || __atomic_load_n( &mirror_io[1], __ATOMIC_SEQ_CST )) return NULL;
    for (i = 0; i < count; ++i)
    {
        unsigned int slot = mirror_output_slot( aliases[i]->key << page_shift );
        if (__atomic_load_n( &mirror_io[slot], __ATOMIC_SEQ_CST )) return NULL;
    }
    --*budget;
    for (i = 0; i < count; ++i)
    {
        void *base = (void *)(UINT_PTR)(aliases[i]->key << page_shift);
        aliases[i]->observed = TRUE;
        if (protected[i]) continue;
        if (mprotect_range( base, 65536, VPROT_WRITEWATCH, 0 ))
        {
            mprotect_range( base, 65536, 0, 0 );
            return NULL;
        }
        set_page_vprot_bits( base, 65536, VPROT_WRITEWATCH, 0 );
    }
    __atomic_store_n( generation, ++mirror_serial, __ATOMIC_RELEASE );
    return generation;
}

NTSTATUS gameos_query_physical_mirrors( const struct gameos_watch_range *ranges, ULONG count,
        struct gameos_read_epoch *epochs, BOOL arm )
{
    unsigned int i, budget = arm ? 8 : 0;
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    sigset_t sigset;

    if (!use_kernel_writewatch || enable_write_exceptions || sizeof(void *) != sizeof(UINT64)
            || host_page_size != 4096 || page_size != 4096) return STATUS_NOT_SUPPORTED;
    if (process_exiting || pthread_sigmask( SIG_BLOCK, &server_block_set, &sigset )) return STATUS_RETRY;
    if (pthread_mutex_trylock( &virtual_mutex ))
    {
        pthread_sigmask( SIG_SETMASK, &sigset, NULL );
        return STATUS_RETRY;
    }
    if (!phys_pool.va_map || phys_pool.file_backed || phys_pool.va_map_overflow
            || phys_pool.frame_size != GAMEOS_PHYS_PAGE_SIZE || phys_pool.writes) goto done;
    if (arm) __atomic_store_n( &mirrors_enabled, 1, __ATOMIC_SEQ_CST );
    memset( epochs, 0, count * sizeof(*epochs) );
    for (i = 0; i < count; ++i)
    {
        UINT64 lo = ranges[i].address, end = lo + ranges[i].size;
        UINT64 *first, *last;

        if (!lo || end <= lo || ranges[i].size > 65536 || end > (UINT_PTR)address_space_limit) continue;
        if (!(first = mirror_frame_locked( lo, &budget ))) continue;
        last = first;
        if ((lo ^ (end - 1)) >= 65536 && !(last = mirror_frame_locked( end - 1, &budget ))) continue;
        epochs[i].region_address = (UINT_PTR)first;
        epochs[i].global_address = (UINT_PTR)last;
        epochs[i].sequence = max(*first, *last);
    }
    status = STATUS_SUCCESS;
done:
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
}

/* The kernel probe observes writes still pending. The reset journal covers
 * writes that another consumer has already collected. Take the new ticket
 * before probing, and only accept the result after any overlapping
 * lock-free reset has published its journal entries. A later reset cannot
 * hide a write from the completed probe. */
NTSTATUS gameos_query_private_delta( struct gameos_private_delta *delta )
{
#ifdef USE_UFFD_WRITEWATCH
    UINT64 address = delta->address, size = delta->size, previous = delta->sequence, serial;
    UINT_PTR base, end, pos, i, first, last;
    struct page_region regions[128];
    struct pm_scan_arg arg = { .size = sizeof(arg), .vec = (UINT_PTR)regions, .vec_len = ARRAY_SIZE(regions),
            .category_mask = PAGE_IS_WPALLOWED, .return_mask = PAGE_IS_WPALLOWED | PAGE_IS_WRITTEN };
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    struct file_view *view;
    sigset_t sigset;
    BYTE vprot;
    int count;

    if (!use_kernel_writewatch || enable_write_exceptions || sizeof(void *) != sizeof(UINT64)
            || host_page_size != 4096 || page_size != 4096) return STATUS_NOT_SUPPORTED;
    if (!address || !size || size > (8u << 20) || address >= (UINT_PTR)address_space_limit
            || size > (UINT_PTR)address_space_limit - address) return STATUS_INVALID_PARAMETER;
    base = address & ~page_mask;
    end = (address + size + page_mask) & ~page_mask;
    if (process_exiting || pthread_sigmask( SIG_BLOCK, &server_block_set, &sigset )) return STATUS_RETRY;
    if (pthread_mutex_trylock( &virtual_mutex ))
    {
        pthread_sigmask( SIG_SETMASK, &sigset, NULL );
        return STATUS_RETRY;
    }
    if (!(view = find_view( (void *)base, end - base )) || !gameos_private_watch_view( view )
            || !(view->protect & VPROT_WRITEWATCH) || (view->protect & VPROT_PHYSICAL)
            || get_vprot_range_size( (void *)base, end - base, ~VPROT_WRITEWATCH, &vprot ) != end - base
            || !(vprot & VPROT_COMMITTED) || (vprot & VPROT_GUARD)
            || !(vprot & (VPROT_READ | VPROT_WRITE | VPROT_WRITECOPY))) goto done;

    if (!__atomic_load_n( &private_serial, __ATOMIC_RELAXED ))
        __atomic_store_n( &private_serial, 1, __ATOMIC_SEQ_CST );
    for (i = base >> 16; i <= (end - 1) >> 16; ++i)
    {
        UINT64 *stamp = private_region( i );
        if (!__atomic_load_n( stamp, __ATOMIC_RELAXED )) __atomic_store_n( stamp, 1, __ATOMIC_RELEASE );
    }
    serial = __atomic_load_n( &private_serial, __ATOMIC_SEQ_CST );
    arg.start = pos = base;
    arg.end = first = end;
    last = base;
    count = ioctl( pagemap_fd, PAGEMAP_SCAN, &arg );
    if (count < 0 || arg.walk_end != end) goto done;
    if (__atomic_load_n( &phys_watch_batches, __ATOMIC_SEQ_CST ))
    {
        status = STATUS_RETRY;
        goto done;
    }
    for (i = 0; i < count; ++i)
    {
        if (regions[i].start != pos) goto done;
        pos = regions[i].end;
        if (!(regions[i].categories & PAGE_IS_WRITTEN)) continue;
        first = min( first, regions[i].start );
        last = pos;
    }
    if (pos != end) goto done;
    if (!previous || previous > serial || __atomic_load_n( &private_all, __ATOMIC_ACQUIRE ) > previous)
    {
        first = base;
        last = end;
    }
    else
    {
        for (i = base >> 16; i <= (end - 1) >> 16; ++i)
        {
            if (__atomic_load_n( private_region( i ), __ATOMIC_ACQUIRE ) <= previous) continue;
            first = min( first, i << 16 );
            last = max( last, (i + 1) << 16 );
        }
    }
    delta->first = first < last ? max( first, address ) - address : 0;
    delta->end = first < last ? min( last, address + size ) - address : 0;
    delta->sequence = serial;
    status = STATUS_SUCCESS;
done:
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
    return status;
#else
    return STATUS_NOT_SUPPORTED;
#endif
}

NTSTATUS gameos_enable_write_watch( void *base, SIZE_T size, BOOL private_only )
{
    NTSTATUS status = STATUS_NOT_SUPPORTED;
#ifdef USE_UFFD_WRITEWATCH
    sigset_t sigset;
    struct file_view *view;
    char *cur, *end;

    if (!base || !size || (UINT_PTR)base > ~(UINT_PTR)0 - page_mask
            || size > ~(UINT_PTR)0 - (UINT_PTR)base - page_mask) return STATUS_INVALID_PARAMETER;
    if (!use_kernel_writewatch) return STATUS_NOT_SUPPORTED;

    size = ROUND_SIZE( base, size, page_mask );
    base = ROUND_ADDR( base, page_mask );
    cur = base;
    end = cur + size;

    server_enter_uninterrupted_section( &virtual_mutex, &sigset );
    status = STATUS_SUCCESS;
    while (cur < end)
    {
        view = find_view( cur, page_size );
        if (!view) { status = STATUS_INVALID_PARAMETER; break; }
        if (view->protect & SEC_IMAGE) { status = STATUS_NOT_SUPPORTED; break; }
        if (private_only && (!gameos_private_watch_view( view ) || (char *)view->base + view->size < end
                || ((view->protect & VPROT_WRITEWATCH) && !view->gameos_write_watch)))
        {
            status = STATUS_NOT_SUPPORTED;
            break;
        }
        if (!(view->protect & VPROT_WRITEWATCH))
        {
            view->protect |= VPROT_WRITEWATCH;
            if (!kernel_writewatch_register_range( view, view->base, view->size, FALSE ))
            {
                view->protect &= ~VPROT_WRITEWATCH;
                status = STATUS_NOT_SUPPORTED;
                break;
            }
            view->gameos_write_watch = TRUE;
            watch_layout_changed( (UINT_PTR)view->base, (UINT_PTR)view->base + view->size );
        }
        else if (!gameos_repair_write_watch( view, cur, min(end, (char *)view->base + view->size) ))
        {
            status = STATUS_NOT_SUPPORTED;
            break;
        }
        cur = (char *)view->base + view->size;
    }
    server_leave_uninterrupted_section( &virtual_mutex, &sigset );
#endif
    return status;
}

/***********************************************************************
 *             NtMapUserPhysicalPagesScatter   (NTDLL.@)
 */
NTSTATUS WINAPI NtMapUserPhysicalPagesScatter( void **addrs, ULONG_PTR count, ULONG_PTR *pfns )
{
    ULONG_PTR i = 0;
    SIZE_T frame_size = is_gameos_mode() ? GAMEOS_PHYS_PAGE_SIZE : page_size;
    NTSTATUS status = STATUS_SUCCESS;

    TRACE( "(%p, %lu, %p)\n", addrs, count, pfns );
    if (!addrs || !count) return STATUS_INVALID_PARAMETER;

    while (i < count)
    {
        ULONG_PTR end = i + 1;
        if (!addrs[i]) { i++; continue; }
        while (end < count && addrs[end] == (char *)addrs[i] + (end - i) * frame_size)
            end++;
        do
        {
            ULONG_PTR mapped;
            status = map_user_physical_pages( addrs[i], end - i, pfns ? &pfns[i] : NULL, &mapped );
            if (status) return status;
            i += mapped;
        } while (i < end);
    }
    return status;
}
