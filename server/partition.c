/*
 * Server-side memory partition object management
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

#include "config.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winternl.h"

#include "handle.h"
#include "process.h"
#include "request.h"

#define MEMORY_PARTITION_QUERY_ACCESS  0x0001
#define MEMORY_PARTITION_MODIFY_ACCESS 0x0002
#define MEMORY_PARTITION_ALL_ACCESS    (STANDARD_RIGHTS_REQUIRED | MEMORY_PARTITION_QUERY_ACCESS | MEMORY_PARTITION_MODIFY_ACCESS)

static const WCHAR partition_name[] = {'P','a','r','t','i','t','i','o','n'};

struct type_descr partition_type =
{
    { partition_name, sizeof(partition_name) },
    MEMORY_PARTITION_ALL_ACCESS,
    {
        STANDARD_RIGHTS_READ | MEMORY_PARTITION_QUERY_ACCESS,
        STANDARD_RIGHTS_WRITE | MEMORY_PARTITION_MODIFY_ACCESS,
        STANDARD_RIGHTS_EXECUTE,
        MEMORY_PARTITION_ALL_ACCESS
    },
};

struct memory_partition
{
    struct object obj;
    unsigned int  partition_id;
};

struct partition_init_data
{
    unsigned int partition_id;
};

static void partition_dump( struct object *obj, int verbose );
static bool partition_init( struct object *obj, const void *init_data );

static const struct object_ops partition_ops =
{
    .size = sizeof(struct memory_partition),
    .type = &partition_type,
    .dump = partition_dump,
    .init = partition_init,
};

static void partition_dump( struct object *obj, int verbose )
{
    struct memory_partition *part = (struct memory_partition *)obj;
    assert( obj->ops == &partition_ops );
    fprintf( stderr, "MemoryPartition id=%u\n", part->partition_id );
}

static bool partition_init( struct object *obj, const void *init_data )
{
    struct memory_partition *part = (struct memory_partition *)obj;
    const struct partition_init_data *data = init_data;
    part->partition_id = data ? data->partition_id : 0;
    return true;
}

struct object *create_memory_partition( struct object *root, struct unicode_str name,
                                        unsigned int attr, unsigned int partition_id )
{
    struct partition_init_data data = { .partition_id = partition_id };
    struct object_params params =
    {
        .ops       = &partition_ops,
        .root      = root,
        .name      = name,
        .attr      = attr,
        .init_data = &data,
    };
    return create_named_object( &params );
}

DECL_HANDLER(open_partition)
{
    reply->handle = open_object( current->process, req->rootdir, req->access,
                                 &partition_ops, get_req_unicode_str(), req->attributes );
}

DECL_HANDLER(get_partition_info)
{
    struct memory_partition *part;

    if ((part = (struct memory_partition *)get_handle_obj( current->process, req->handle,
                                                           MEMORY_PARTITION_QUERY_ACCESS, &partition_ops )))
    {
        reply->partition_id = part->partition_id;
        release_object( part );
    }
}
