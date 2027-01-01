/*
 * Copyright 2016 Józef Kucia for CodeWeavers
 * Copyright 2016 Henri Verbeet for CodeWeavers
 * Copyright 2021 Conor McCarthy for CodeWeavers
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

#include "vkd3d_private.h"
#include "wine/d3d12_private.h"
#include <math.h>

static const struct ID3D12Fence1Vtbl d3d12_fence_vtbl;

static void d3d12_fence_incref(struct d3d12_fence *fence);
static void d3d12_fence_decref(struct d3d12_fence *fence);
static HRESULT d3d12_fence_signal(struct d3d12_fence *fence, uint64_t value, VkFence vk_fence, bool on_cpu);
static void d3d12_fence_signal_timeline_semaphore(struct d3d12_fence *fence, uint64_t timeline_value);
static HRESULT d3d12_command_queue_signal(struct d3d12_command_queue *command_queue,
        struct d3d12_fence *fence, uint64_t value);
static void d3d12_command_queue_submit_locked(struct d3d12_command_queue *queue);
static HRESULT d3d12_command_queue_flush_ops(struct d3d12_command_queue *queue, bool *flushed_any);
static HRESULT d3d12_command_queue_flush_ops_locked(struct d3d12_command_queue *queue, bool *flushed_any);
static bool d3d12_command_queue_op_array_append(struct d3d12_command_queue_op_array *array,
        size_t count, const struct vkd3d_cs_op_data *ops);
static HRESULT vkd3d_enqueue_timeline_semaphore(struct vkd3d_fence_worker *worker, VkSemaphore semaphore,
        struct d3d12_fence *fence, uint64_t value, struct vkd3d_queue *queue);

static void vkd3d_resource_list_cleanup(struct vkd3d_resource_list *list)
{
    vkd3d_free(list->resources);
}

static void vkd3d_resource_list_init(struct vkd3d_resource_list *list)
{
    list->resources = NULL;
    list->count = 0;
    list->capacity = 0;
}

static bool vkd3d_resource_list_contains(const struct vkd3d_resource_list *list, struct d3d12_resource *resource)
{
    size_t i;

    for (i = 0; i < list->count; i++)
    {
        if (list->resources[i] == resource)
            return true;
    }

    return false;
}

static void vkd3d_resource_list_append(struct vkd3d_resource_list *list, struct d3d12_resource *resource)
{
    if (!vkd3d_array_reserve((void **)&list->resources, &list->capacity, list->count + 1, sizeof(*list->resources)))
        ERR("Failed to grow resource list.\n");
    list->resources[list->count++] = resource;
}

static void vkd3d_resource_list_clear(struct vkd3d_resource_list *list)
{
    list->count = 0;
}

static void vkd3d_null_event_signal(struct vkd3d_null_event *e)
{
    vkd3d_mutex_lock(&e->mutex);
    e->signalled = true;
    vkd3d_cond_signal(&e->cond);
    vkd3d_mutex_unlock(&e->mutex);
}

void vkd3d_null_event_wait(struct vkd3d_null_event *e)
{
    vkd3d_mutex_lock(&e->mutex);
    while (!e->signalled)
        vkd3d_cond_wait(&e->cond, &e->mutex);
    e->signalled = false;
    vkd3d_mutex_unlock(&e->mutex);
}

void vkd3d_null_event_cleanup(struct vkd3d_null_event *e)
{
    vkd3d_cond_destroy(&e->cond);
    vkd3d_mutex_destroy(&e->mutex);
}

void vkd3d_null_event_init(struct vkd3d_null_event *e)
{
    vkd3d_mutex_init(&e->mutex);
    vkd3d_cond_init(&e->cond);
    e->signalled = false;
}

HRESULT vkd3d_signal_null_event(HANDLE h)
{
    vkd3d_null_event_signal(h);

    return S_OK;
}

/* A recording may be executed more than once, even in a single submission.
 * Snapshot its identity with the command buffer, never the mutable list at
 * submit time. The history describes attempts, not GPU completions. */
struct vkd3d_checkpoint_recording
{
    uintptr_t id, list;
    unsigned int operations;
};

/* Keep the recording site even for backend work without a guest pipeline.
 * The static pair costs one pointer in history, just like the command name. */
struct vkd3d_checkpoint_site
{
    const char *name;
    const char *recorder;
};

struct vkd3d_checkpoint_op
{
    uintptr_t id;
    const struct vkd3d_checkpoint_site *site;
    uint64_t shader, ps, a, b, c;
    size_t shader_size, ps_size;
};

#define VKD3D_MAX_CHECKPOINT_STRIDE 32

struct vkd3d_checkpoint_ops
{
    struct vkd3d_mutex mutex;
    unsigned int cursor, stride;
    struct vkd3d_checkpoint_op entries[131072];
};

/* A command list has a single recording thread. Only level 2 needs the
 * extra storage. Publish complete blocks and the tail before submission
 * so fault reporting never needs to dereference a live command list. */
struct vkd3d_checkpoint_list
{
    struct d3d12_command_list list;
    unsigned int count;
    struct vkd3d_checkpoint_op pending[32];
};

static void vkd3d_checkpoint_flush(struct vkd3d_checkpoint_list *recording)
{
    struct vkd3d_checkpoint_ops *ops = recording->list.device->checkpoint_ops;
    unsigned int pos, first;

    if (!recording->count) return;
    vkd3d_mutex_lock(&ops->mutex);
    pos = ops->cursor % ARRAY_SIZE(ops->entries);
    first = min(recording->count, ARRAY_SIZE(ops->entries) - pos);
    memcpy(ops->entries + pos, recording->pending, first * sizeof(*ops->entries));
    if (recording->count > first)
        memcpy(ops->entries, recording->pending + first, (recording->count - first) * sizeof(*ops->entries));
    ops->cursor += recording->count;
    vkd3d_mutex_unlock(&ops->mutex);
    recording->count = 0;
}

void vkd3d_checkpoint_ops_init(struct d3d12_device *device)
{
    const char *option = getenv("VKD3D_CHECKPOINT_STRIDE");
    unsigned long stride = 1;
    char *end;

    if (sizeof(uintptr_t) < sizeof(uint64_t)
            || !(device->checkpoint_ops = vkd3d_calloc(1, sizeof(*device->checkpoint_ops))))
    {
        WARN("Operation checkpoints unavailable, keeping list boundaries only.\n");
        return;
    }
    vkd3d_mutex_init(&device->checkpoint_ops->mutex);
    if (option && *option)
    {
        stride = strtoul(option, &end, 10);
        if (*option < '0' || *option > '9' || *end || !stride || stride > VKD3D_MAX_CHECKPOINT_STRIDE)
        {
            WARN("Invalid VKD3D_CHECKPOINT_STRIDE, keeping per-command markers.\n");
            stride = 1;
        }
    }
    device->checkpoint_ops->stride = stride;
    if (stride > 1)
        ERR("CHECKPOINT_STRIDE commands=%lu\n", stride);
}

void vkd3d_checkpoint_ops_cleanup(struct d3d12_device *device)
{
    if (!device->checkpoint_ops) return;
    vkd3d_mutex_destroy(&device->checkpoint_ops->mutex);
    vkd3d_free(device->checkpoint_ops);
}

/* On 64-bit hosts the high 40 bits identify the recording. The low bits
 * hold a one-based command index and the begin/end bit. Reserve index zero
 * for list boundaries and the largest index for overflow. A replay can
 * outlive the detail ring, so never use a ring slot as a marker. */
#define VKD3D_CHECKPOINT_SHIFT 24
#define VKD3D_CHECKPOINT_MASK ((1u << VKD3D_CHECKPOINT_SHIFT) - 1)

static uintptr_t vkd3d_checkpoint_work(struct d3d12_command_list *list, const struct vkd3d_checkpoint_site *site,
        const struct d3d12_pipeline_state *state, uint64_t a, uint64_t b, uint64_t c)
{
    struct vkd3d_checkpoint_list *recording = CONTAINING_RECORD(list, struct vkd3d_checkpoint_list, list);
    struct vkd3d_checkpoint_ops *ops = list->device->checkpoint_ops;
    uintptr_t id = list->checkpoint_id;

    if (list->checkpoint_operations >= (VKD3D_CHECKPOINT_MASK >> 1) - 1)
    {
        list->checkpoint_operations = VKD3D_CHECKPOINT_MASK >> 1;
        return id | (VKD3D_CHECKPOINT_MASK - 1);
    }
    id |= ++list->checkpoint_operations << 1;
    recording->pending[recording->count++] = (struct vkd3d_checkpoint_op)
    {
        id, site, state ? state->checkpoint_shader : 0, state ? state->checkpoint_ps : 0, a, b, c,
        state ? state->checkpoint_shader_size : 0, state ? state->checkpoint_ps_size : 0,
    };
    if (recording->count == ARRAY_SIZE(recording->pending))
        vkd3d_checkpoint_flush(recording);
    /* Preserve every command in CPU history. In grouped mode the list
     * boundaries cover the first and last partial groups, and only a
     * completed group needs an additional GPU progress marker. */
    if (ops->stride > 1 && list->checkpoint_operations % ops->stride)
        return 0;
    return id;
}

/* Bracket the actual Vulkan command after validation and batching. In
 * particular, a multi-draw or a counted indirect stays a single command. */
#define VK_WORK(cmd, state, a, b, c, ...) do { \
    uintptr_t id_ = 0; \
    if (list->device->checkpoint_ops) \
    { \
        static const struct vkd3d_checkpoint_site site_ = {#cmd, __func__}; \
        id_ = vkd3d_checkpoint_work(list, &site_, state, a, b, c); \
        if (list->device->checkpoint_ops->stride == 1) \
            VK_CALL(vkCmdSetCheckpointNV(list->vk_command_buffer, (const void *)id_)); \
    } \
    VK_CALL(cmd(list->vk_command_buffer, __VA_ARGS__)); \
    if (id_) VK_CALL(vkCmdSetCheckpointNV(list->vk_command_buffer, (const void *)(id_ | 1))); \
} while (0)

struct vkd3d_checkpoint_entry
{
    struct vkd3d_checkpoint_recording recording;
    uint64_t batch, retire_seq;
    unsigned int index, count;
};

struct vkd3d_checkpoint_history
{
    /* A blocked driver call can own the queue mutex during a watchdog dump. */
    struct vkd3d_mutex mutex;
    uint64_t batch, total;
    struct vkd3d_checkpoint_entry entries[1024];
    const char *timeout_name;
    uint32_t timeout_report;
};

static void vkd3d_queue_record_checkpoints(struct vkd3d_queue *queue, const struct vkd3d_cs_execute *execute,
        uint64_t retire_seq)
{
    struct vkd3d_checkpoint_history *history = queue->checkpoint_history;
    const struct vkd3d_checkpoint_recording *recordings;
    unsigned int i;

    if (!history) return;
    recordings = (const struct vkd3d_checkpoint_recording *)&execute->buffers[execute->buffer_count];
    vkd3d_mutex_lock(&history->mutex);
    ++history->batch;
    for (i = 0; i < execute->buffer_count; ++i)
        history->entries[history->total++ % ARRAY_SIZE(history->entries)] =
                (struct vkd3d_checkpoint_entry){recordings[i], history->batch, retire_seq, i, execute->buffer_count};
    vkd3d_mutex_unlock(&history->mutex);
}

/* Opt-in execution intervals. Keep the timestamps inside the original
 * submit, including its semaphore dependencies. Only read an old slot
 * after its fence signals. The caller holds the physical queue mutex. */
#define VKD3D_INTERVAL_COUNT 128

struct vkd3d_queue_interval
{
    VkFence fence;
    uint64_t serial, sent, returned;
    unsigned int buffers, waits, signals;
    unsigned int upload_prefix, extra_uploads;
};

struct vkd3d_queue_intervals
{
    VkCommandPool pool;
    VkQueryPool queries;
    /* Start, end, and an optional boundary after leading upload lists. */
    VkCommandBuffer stamps[3 * VKD3D_INTERVAL_COUNT];
    struct vkd3d_queue_interval slots[VKD3D_INTERVAL_COUNT];
    VkCommandBuffer *buffers;
    size_t capacity;
    uint64_t submitted;
    bool stopped;
};

/* The CRT can issue separate unbuffered writes for each field of fprintf.
 * Assemble each record before taking the stream lock so a concurrent Wine
 * trace doesn't split it, and keep file I/O under the queue lock short. */
static bool VKD3D_PRINTF_FUNC(1, 2) vkd3d_intervals_log(const char *format, ...)
{
    char line[512];
    va_list args;
    int len;

    va_start(args, format);
    len = vsnprintf(line, sizeof(line), format, args);
    va_end(args);

    return len > 0 && (size_t)len < sizeof(line) && fwrite(line, 1, len, stderr) == (size_t)len;
}

static void vkd3d_intervals_stop(struct vkd3d_queue *queue, const char *reason)
{
    if (!queue->intervals || queue->intervals->stopped)
        return;

    vkd3d_intervals_log("VKSPAN_SKIP q=%p reason=%s\n", queue, reason);
    queue->intervals->stopped = true;
}

static bool vkd3d_intervals_init(struct vkd3d_queue *queue)
{
    const struct vkd3d_vk_device_procs *vk_procs = &queue->device->vk_procs;
    struct vkd3d_queue_intervals *t = queue->intervals;
    VkDevice device = queue->device->vk_device;
    VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .queueFamilyIndex = queue->vk_family_index};
    VkQueryPoolCreateInfo queries = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = ARRAY_SIZE(t->stamps)};
    VkCommandBufferAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = queries.queryCount};
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkCommandPool command_pool;
    VkQueryPool query_pool;
    unsigned int i;

    /* Some transfer-only queues support timestamps but cannot record
     * vkCmdResetQueryPool. Check on first use, not at device creation. */
    if (!(queue->vk_queue_flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
            || queue->timestamp_bits != 64 || !queue->device->vk_info.EXT_calibrated_timestamps)
        return false;

    if (VK_CALL(vkCreateCommandPool(device, &pool, NULL, &command_pool)) != VK_SUCCESS)
        return false;
    t->pool = alloc.commandPool = command_pool;
    if (VK_CALL(vkCreateQueryPool(device, &queries, NULL, &query_pool)) != VK_SUCCESS)
        return false;
    t->queries = query_pool;
    if (VK_CALL(vkAllocateCommandBuffers(device, &alloc, t->stamps)) != VK_SUCCESS)
        return false;
    for (i = 0; i < ARRAY_SIZE(t->stamps); ++i)
    {
        VkCommandBuffer cb = t->stamps[i];

        if (VK_CALL(vkBeginCommandBuffer(cb, &begin)) != VK_SUCCESS)
            return false;
        if (!(i % 3))
        {
            VkFence fence;

            if (VK_CALL(vkCreateFence(device, &fence_info, NULL, &fence)) != VK_SUCCESS)
                return false;
            t->slots[i / 3].fence = fence;
            VK_CALL(vkCmdResetQueryPool(cb, t->queries, i, 3));
        }
        VK_CALL(vkCmdWriteTimestamp(cb, i % 3 ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT
                : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, t->queries, i));
        if (VK_CALL(vkEndCommandBuffer(cb)) != VK_SUCCESS)
            return false;
    }
    return true;
}

static bool vkd3d_intervals_calibrate(struct vkd3d_queue *queue)
{
    const struct vkd3d_vk_device_procs *vk_procs = &queue->device->vk_procs;
    VkCalibratedTimestampInfoEXT info = {.sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT,
            .timeDomain = VK_TIME_DOMAIN_DEVICE_EXT};
    LARGE_INTEGER before, after, freq;
    uint64_t gpu, deviation;

    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&before);
    if (VK_CALL(vkGetCalibratedTimestampsEXT(queue->device->vk_device, 1, &info, &gpu, &deviation)) != VK_SUCCESS)
        return false;
    QueryPerformanceCounter(&after);
    return vkd3d_intervals_log("VKCAL q=%p clock=%llu cpu=%llu freq=%llu gpu=%llu ns=%.9f err=%llu ticks=%llu device=%p\n",
            queue, (unsigned long long)GetTickCount64(),
            (unsigned long long)(before.QuadPart + (after.QuadPart - before.QuadPart) / 2),
            (unsigned long long)freq.QuadPart, (unsigned long long)gpu, queue->device->vk_info.device_limits.timestampPeriod,
            (unsigned long long)deviation, (unsigned long long)(after.QuadPart - before.QuadPart), queue->device);
}

static bool vkd3d_intervals_read(struct vkd3d_queue *queue, unsigned int index)
{
    const struct vkd3d_vk_device_procs *vk_procs = &queue->device->vk_procs;
    struct vkd3d_queue_intervals *t = queue->intervals;
    const struct vkd3d_queue_interval *s = &t->slots[index];
    unsigned int count = s->upload_prefix && s->upload_prefix < s->buffers ? 3 : 2;
    uint64_t timestamps[3], upload_end = 0;

    if (VK_CALL(vkGetQueryPoolResults(queue->device->vk_device, t->queries, 3 * index, count, sizeof(timestamps),
            timestamps, sizeof(timestamps[0]), VK_QUERY_RESULT_64_BIT)) != VK_SUCCESS)
        return false;
    if (s->upload_prefix)
        upload_end = timestamps[count - 1];
    return vkd3d_intervals_log("VKSPAN q=%p seq=%llu cpu=%llu begin=%llu end=%llu n=%u wait=%u signal=%u"
            " up=%llu prefix=%u extra=%u returned=%llu\n", queue, (unsigned long long)s->serial, (unsigned long long)s->sent,
            (unsigned long long)timestamps[0], (unsigned long long)timestamps[1], s->buffers, s->waits, s->signals,
            (unsigned long long)upload_end, s->upload_prefix, s->extra_uploads, (unsigned long long)s->returned);
}

static void vkd3d_intervals_destroy(struct vkd3d_queue *queue)
{
    const struct vkd3d_vk_device_procs *vk_procs = &queue->device->vk_procs;
    struct vkd3d_queue_intervals *t = queue->intervals;
    VkDevice device = queue->device->vk_device;
    unsigned int i;

    if (!t)
        return;

    if (t->submitted)
    {
        uint64_t first = t->submitted > ARRAY_SIZE(t->slots) ? t->submitted - ARRAY_SIZE(t->slots) : 0;
        uint64_t j;
        VkFence fences[VKD3D_INTERVAL_COUNT];
        unsigned int count = 0;

        /* Later, unmeasured submissions can be blocked on unrelated
         * waits. Only the marked submissions own these query objects. */
        for (i = 0; i < ARRAY_SIZE(t->slots); ++i)
            if (t->slots[i].serial)
                fences[count++] = t->slots[i].fence;
        if (count && VK_CALL(vkWaitForFences(device, count, fences, VK_TRUE, UINT64_MAX)) != VK_SUCCESS)
            vkd3d_intervals_stop(queue, "retire");
        if (!t->stopped && !vkd3d_intervals_calibrate(queue))
            vkd3d_intervals_stop(queue, "clock");
        for (j = first; !t->stopped && j < t->submitted; ++j)
            if (!vkd3d_intervals_read(queue, j % ARRAY_SIZE(t->slots)))
                vkd3d_intervals_stop(queue, "read");
    }
    for (i = 0; i < ARRAY_SIZE(t->slots); ++i)
        if (t->slots[i].fence)
            VK_CALL(vkDestroyFence(device, t->slots[i].fence, NULL));
    if (t->pool)
        VK_CALL(vkDestroyCommandPool(device, t->pool, NULL));
    if (t->queries)
        VK_CALL(vkDestroyQueryPool(device, t->queries, NULL));
    vkd3d_free(t->buffers);
    vkd3d_free(t);
}

static DECLSPEC_NOINLINE VkResult vkd3d_submit_interval(struct vkd3d_queue *queue, const VkSubmitInfo *submit,
        const struct vkd3d_cs_execute *execute)
{
    const struct vkd3d_vk_device_procs *vk_procs = &queue->device->vk_procs;
    struct vkd3d_queue_intervals *t = queue->intervals;
    VkDevice device = queue->device->vk_device;
    unsigned int index = t->submitted % ARRAY_SIZE(t->slots);
    struct vkd3d_queue_interval *s = &t->slots[index];
    unsigned int prefix = execute->upload_prefix, count = 0;
    VkSubmitInfo marked = *submit;
    LARGE_INTEGER now;
    VkResult vr;

    if (!t->submitted && !vkd3d_intervals_init(queue))
        vkd3d_intervals_stop(queue, "setup");
    else if (s->serial && (VK_CALL(vkGetFenceStatus(device, s->fence)) != VK_SUCCESS
            || !vkd3d_intervals_read(queue, index)))
        vkd3d_intervals_stop(queue, "reuse");
    else if (!index && !vkd3d_intervals_calibrate(queue))
        vkd3d_intervals_stop(queue, "clock");
    else if (submit->commandBufferCount > UINT32_MAX - 3 || !vkd3d_array_reserve((void **)&t->buffers,
            &t->capacity, submit->commandBufferCount + 3, sizeof(*t->buffers)))
        vkd3d_intervals_stop(queue, "buffers");

    if (!t->stopped && s->serial)
    {
        s->serial = 0;
        if (VK_CALL(vkResetFences(device, 1, &s->fence)) != VK_SUCCESS)
            vkd3d_intervals_stop(queue, "reset");
    }
    if (t->stopped)
        return VK_CALL(vkQueueSubmit(queue->vk_queue, 1, submit, VK_NULL_HANDLE));

    t->buffers[count++] = t->stamps[3 * index];
    if (prefix)
    {
        memcpy(t->buffers + count, submit->pCommandBuffers, prefix * sizeof(*t->buffers));
        count += prefix;
        if (prefix < submit->commandBufferCount)
            t->buffers[count++] = t->stamps[3 * index + 2];
    }
    if (prefix < submit->commandBufferCount)
    {
        memcpy(t->buffers + count, submit->pCommandBuffers + prefix,
                (submit->commandBufferCount - prefix) * sizeof(*t->buffers));
        count += submit->commandBufferCount - prefix;
    }
    t->buffers[count++] = t->stamps[3 * index + 1];
    marked.pCommandBuffers = t->buffers;
    marked.commandBufferCount = count;
    s->upload_prefix = prefix;
    s->extra_uploads = execute->extra_uploads;
    s->buffers = submit->commandBufferCount;
    s->waits = submit->waitSemaphoreCount;
    s->signals = submit->signalSemaphoreCount;
    QueryPerformanceCounter(&now);
    s->sent = now.QuadPart;
    vr = VK_CALL(vkQueueSubmit(queue->vk_queue, 1, &marked, s->fence));
    if (vr == VK_SUCCESS)
    {
        /* GPU execution may begin or even finish before the driver returns. */
        QueryPerformanceCounter(&now);
        s->returned = now.QuadPart;
        s->serial = ++t->submitted;
    }
    else
        vkd3d_intervals_stop(queue, "submit");
    return vr;
}

HRESULT vkd3d_queue_create(struct d3d12_device *device,
        uint32_t family_index, uint32_t queue_index, const VkQueueFamilyProperties *properties, struct vkd3d_queue **queue)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    struct vkd3d_queue *object;
    const char *intervals = getenv("VKD3D_QUEUE_INTERVALS");
    VkResult vr;

    if (!(object = vkd3d_calloc(1, sizeof(*object))))
        return E_OUTOFMEMORY;

    /* A queue missing its completion timeline would be invisible to
     * descriptor and allocation retirement on a timeline device. */
    if (device->vk_info.KHR_timeline_semaphore
            && (vr = vkd3d_create_timeline_semaphore(device, 0, &object->retire_timeline)) < 0)
    {
        vkd3d_free(object);
        return hresult_from_vk_result(vr);
    }

    vkd3d_mutex_init(&object->mutex);
    object->checkpoint_history = NULL;
    object->intervals = NULL;
    if (intervals && !strcmp(intervals, "1") && !(object->intervals = vkd3d_calloc(1, sizeof(*object->intervals))))
        vkd3d_intervals_log("VKSPAN_SKIP q=%p reason=allocation\n", object);
    if (device->queue_checkpoints)
    {
        if ((object->checkpoint_history = vkd3d_calloc(1, sizeof(*object->checkpoint_history))))
            vkd3d_mutex_init(&object->checkpoint_history->mutex);
        else
            WARN("Failed to allocate queue checkpoint history.\n");
    }

    object->completed_sequence_number = 0;
    object->submitted_sequence_number = 0;
    object->device = device;
    object->sparse_timeline = VK_NULL_HANDLE;
    object->sparse_timeline_value = 0;
    object->sparse_wait_pending = false;
    object->sparse_execute_signaled = false;
    object->sparse_failed = false;

    object->retire_next_seq = 0;
    object->retire_inflight_seq = 0;
    object->retire_completed_seq = 0;
    vkd3d_mutex_init(&object->retire_mutex);
    list_init(&object->retire_pending);
    object->retire_enqueued_execs = 0;
    object->retire_submitted_execs = 0;

    object->vk_family_index = family_index;
    object->vk_queue_flags = properties->queueFlags;
    object->timestamp_bits = properties->timestampValidBits;

    object->semaphores = NULL;
    object->semaphores_size = 0;
    object->semaphore_count = 0;

    memset(object->old_vk_semaphores, 0, sizeof(object->old_vk_semaphores));

    VK_CALL(vkGetDeviceQueue(device->vk_device, family_index, queue_index, &object->vk_queue));

    TRACE("Created queue %p for queue family index %u, queue index %u.\n", object, family_index, queue_index);

    *queue = object;

    return S_OK;
}

void vkd3d_queue_destroy(struct vkd3d_queue *queue, struct d3d12_device *device)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    unsigned int i;

    vkd3d_mutex_lock(&queue->mutex);

    vkd3d_intervals_destroy(queue);

    if (queue->sparse_timeline)
    {
        const VkSemaphoreWaitInfoKHR wait = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO_KHR,
                NULL, 0, 1, &queue->sparse_timeline, &queue->sparse_timeline_value};
        VkResult vr;

        if (queue->sparse_timeline_value
                && (vr = VK_CALL(vkWaitSemaphoresKHR(device->vk_device, &wait, UINT64_MAX))) < 0)
            WARN("Failed to retire sparse binds, vr %d.\n", vr);
        VK_CALL(vkDestroySemaphore(device->vk_device, queue->sparse_timeline, NULL));
    }
    if (queue->retire_timeline)
    {
        const VkSemaphoreWaitInfoKHR wait = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO_KHR,
                NULL, 0, 1, &queue->retire_timeline, &queue->retire_next_seq};

        if (queue->retire_next_seq && d3d12_device_removed_reason(device) == S_OK)
            VK_CALL(vkWaitSemaphoresKHR(device->vk_device, &wait, UINT64_MAX));
        VK_CALL(vkDestroySemaphore(device->vk_device, queue->retire_timeline, NULL));
        queue->retire_timeline = VK_NULL_HANDLE;
    }

    for (i = 0; i < queue->semaphore_count; ++i)
        VK_CALL(vkDestroySemaphore(device->vk_device, queue->semaphores[i].vk_semaphore, NULL));

    vkd3d_free(queue->semaphores);
    if (queue->checkpoint_history)
    {
        vkd3d_mutex_destroy(&queue->checkpoint_history->mutex);
        vkd3d_free(queue->checkpoint_history);
    }

    for (i = 0; i < ARRAY_SIZE(queue->old_vk_semaphores); ++i)
    {
        if (queue->old_vk_semaphores[i])
            VK_CALL(vkDestroySemaphore(device->vk_device, queue->old_vk_semaphores[i], NULL));
    }

    vkd3d_mutex_unlock(&queue->mutex);

    VKD3D_ASSERT(list_empty(&queue->retire_pending));
    vkd3d_mutex_destroy(&queue->retire_mutex);
    vkd3d_mutex_destroy(&queue->mutex);
    vkd3d_free(queue);
}

static VkQueue vkd3d_queue_lock(struct vkd3d_queue *queue)
{
    TRACE("queue %p.\n", queue);

    vkd3d_mutex_lock(&queue->mutex);

    VKD3D_ASSERT(queue->vk_queue);
    return queue->vk_queue;
}

static void vkd3d_queue_set_sparse_wait(struct vkd3d_queue *queue, VkSubmitInfo *submit,
        VkTimelineSemaphoreSubmitInfo *timeline)
{
    static const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

    timeline->waitSemaphoreValueCount = 1;
    timeline->pWaitSemaphoreValues = &queue->sparse_timeline_value;
    submit->pNext = timeline;
    submit->waitSemaphoreCount = 1;
    submit->pWaitSemaphores = &queue->sparse_timeline;
    submit->pWaitDstStageMask = &stage;
}

static bool vkd3d_queue_submit_sparse_wait(struct vkd3d_queue *queue)
{
    const struct vkd3d_vk_device_procs *vk_procs = &queue->device->vk_procs;
    uint64_t after = queue->sparse_timeline_value + 1;
    VkTimelineSemaphoreSubmitInfo timeline = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
            .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &after};
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .signalSemaphoreCount = 1, .pSignalSemaphores = &queue->sparse_timeline};
    VkResult vr;

    /* A caller issuing its own queue operation cannot attach the wait. */
    vkd3d_queue_set_sparse_wait(queue, &submit, &timeline);
    if ((vr = VK_CALL(vkQueueSubmit(queue->vk_queue, 1, &submit, VK_NULL_HANDLE))) < 0)
    {
        queue->sparse_failed = true;
        vkd3d_device_report_fault(queue->device, vr);
        d3d12_device_mark_as_removed(queue->device, hresult_from_vk_result(vr),
                "Failed to order queue work after a sparse bind, vr %d.", vr);
        return false;
    }
    queue->sparse_timeline_value = after;
    queue->sparse_wait_pending = false;
    return true;
}

VkQueue vkd3d_queue_acquire(struct vkd3d_queue *queue)
{
    VkQueue vk_queue = vkd3d_queue_lock(queue);

    if (!queue->sparse_failed && (!queue->sparse_wait_pending || vkd3d_queue_submit_sparse_wait(queue)))
    {
        /* The caller can submit work without advancing the sparse timeline. */
        if (queue->sparse_execute_signaled)
            queue->sparse_execute_signaled = false;
        return vk_queue;
    }

    vkd3d_queue_release(queue);
    return VK_NULL_HANDLE;
}

void vkd3d_queue_release(struct vkd3d_queue *queue)
{
    TRACE("queue %p.\n", queue);

    vkd3d_mutex_unlock(&queue->mutex);
}

static VkResult vkd3d_queue_wait_idle(struct vkd3d_queue *queue,
        const struct vkd3d_vk_device_procs *vk_procs)
{
    VkQueue vk_queue;
    VkResult vr;

    if ((vk_queue = vkd3d_queue_acquire(queue)))
    {
        vr = VK_CALL(vkQueueWaitIdle(vk_queue));
        vkd3d_queue_release(queue);

        if (vr < 0)
        {
            WARN("Failed to wait for queue, vr %d.\n", vr);
            vkd3d_device_report_fault(queue->device, vr);
        }
    }
    else
    {
        ERR("Failed to acquire queue %p.\n", queue);
        vr = VK_ERROR_DEVICE_LOST;
    }

    return vr;
}

static void vkd3d_queue_update_sequence_number(struct vkd3d_queue *queue,
        uint64_t sequence_number, struct d3d12_device *device)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    unsigned int destroyed_semaphore_count = 0;
    uint64_t completed_sequence_number;
    VkSemaphore vk_semaphore;
    unsigned int i, j;

    vkd3d_mutex_lock(&queue->mutex);

    completed_sequence_number = queue->completed_sequence_number;
    queue->completed_sequence_number = max(sequence_number, queue->completed_sequence_number);

    TRACE("Queue %p sequence number %"PRIu64" -> %"PRIu64".\n",
            queue, completed_sequence_number, queue->completed_sequence_number);

    for (i = 0; i < queue->semaphore_count; ++i)
    {
        if (queue->semaphores[i].sequence_number > queue->completed_sequence_number)
            break;

        vk_semaphore = queue->semaphores[i].vk_semaphore;

        /* Try to store the Vulkan semaphore for reuse. */
        for (j = 0; j < ARRAY_SIZE(queue->old_vk_semaphores); ++j)
        {
            if (queue->old_vk_semaphores[j] == VK_NULL_HANDLE)
            {
                queue->old_vk_semaphores[j] = vk_semaphore;
                vk_semaphore = VK_NULL_HANDLE;
                break;
            }
        }

        if (!vk_semaphore)
            continue;

        VK_CALL(vkDestroySemaphore(device->vk_device, vk_semaphore, NULL));
        ++destroyed_semaphore_count;
    }
    if (i > 0)
    {
        queue->semaphore_count -= i;
        memmove(queue->semaphores, &queue->semaphores[i], queue->semaphore_count * sizeof(*queue->semaphores));
    }

    if (destroyed_semaphore_count)
        TRACE("Destroyed %u Vulkan semaphores.\n", destroyed_semaphore_count);

    vkd3d_mutex_unlock(&queue->mutex);
}

static uint64_t vkd3d_queue_reset_sequence_number_locked(struct vkd3d_queue *queue)
{
    unsigned int i;

    WARN("Resetting sequence number for queue %p.\n", queue);

    queue->completed_sequence_number = 0;
    queue->submitted_sequence_number = 1;

    for (i = 0; i < queue->semaphore_count; ++i)
        queue->semaphores[i].sequence_number = queue->submitted_sequence_number;

    return queue->submitted_sequence_number;
}

static VkResult vkd3d_queue_create_vk_semaphore_locked(struct vkd3d_queue *queue,
        struct d3d12_device *device, VkSemaphore *vk_semaphore)
{
    const struct vkd3d_vk_device_procs *vk_procs;
    VkSemaphoreCreateInfo semaphore_info;
    unsigned int i;
    VkResult vr;

    *vk_semaphore = VK_NULL_HANDLE;

    for (i = 0; i < ARRAY_SIZE(queue->old_vk_semaphores); ++i)
    {
        if ((*vk_semaphore = queue->old_vk_semaphores[i]))
        {
            queue->old_vk_semaphores[i] = VK_NULL_HANDLE;
            break;
        }
    }

    if (*vk_semaphore)
        return VK_SUCCESS;

    vk_procs = &device->vk_procs;

    semaphore_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    semaphore_info.pNext = NULL;
    semaphore_info.flags = 0;
    if ((vr = VK_CALL(vkCreateSemaphore(device->vk_device, &semaphore_info, NULL, vk_semaphore))) < 0)
    {
        WARN("Failed to create Vulkan semaphore, vr %d.\n", vr);
        *vk_semaphore = VK_NULL_HANDLE;
    }

    return vr;
}

/* Fence worker thread */
static HRESULT vkd3d_enqueue_gpu_fence(struct vkd3d_fence_worker *worker,
        VkFence vk_fence, struct d3d12_fence *fence, uint64_t value,
        struct vkd3d_queue *queue, uint64_t queue_sequence_number)
{
    struct vkd3d_waiting_fence *waiting_fence;

    TRACE("worker %p, fence %p, value %#"PRIx64".\n", worker, fence, value);

    vkd3d_mutex_lock(&worker->mutex);

    if (!vkd3d_array_reserve((void **)&worker->fences, &worker->fences_size,
            worker->fence_count + 1, sizeof(*worker->fences)))
    {
        ERR("Failed to add GPU fence.\n");
        vkd3d_mutex_unlock(&worker->mutex);
        return E_OUTOFMEMORY;
    }

    waiting_fence = &worker->fences[worker->fence_count++];
    waiting_fence->fence = fence;
    waiting_fence->value = value;
    waiting_fence->u.vk_fence = vk_fence;
    waiting_fence->queue_sequence_number = queue_sequence_number;

    d3d12_fence_incref(fence);

    vkd3d_cond_signal(&worker->cond);
    vkd3d_mutex_unlock(&worker->mutex);

    return S_OK;
}

/* A watchdog dump must work even when a driver call is blocked. After the
 * CPU history is safe, let one timed-out fence worker on that physical
 * queue sample its retirement timeline. Never publish this diagnostic
 * read as a fence signal or use the output of a failed query. */
static bool vkd3d_recheck_retirement(struct vkd3d_fence_worker *worker)
{
    struct vkd3d_queue *queue = worker->owner->vkd3d_queue;
    struct vkd3d_checkpoint_history *history = queue->checkpoint_history;
    struct d3d12_device *device = worker->device;
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    uint32_t report;
    uint64_t value;
    VkResult vr;

    if (!history || !vk_procs->vkGetSemaphoreCounterValueKHR
            || !(report = vkd3d_atomic_exchange_u32(&history->timeout_report, 0)))
        return false;

    vr = VK_CALL(vkGetSemaphoreCounterValueKHR(device->vk_device, queue->retire_timeline, &value));
    if (vr == VK_SUCCESS)
        ERR("QUEUE_RECHECK queue=%s report=%u completed=%"PRIu64" result=0\n", history->timeout_name, report, value);
    else
        ERR("QUEUE_RECHECK queue=%s report=%u result=%d\n", history->timeout_name, report, vr);
    return vr == VK_ERROR_DEVICE_LOST;
}

static void vkd3d_wait_for_gpu_timeline_semaphore(struct vkd3d_fence_worker *worker,
        const struct vkd3d_waiting_fence *waiting_fence)
{
    struct d3d12_device *device = worker->device;
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkSemaphoreWaitInfoKHR wait_info;
    VkResult vr;

    if (d3d12_device_removed_reason(device) != S_OK)
        return;

    wait_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO_KHR;
    wait_info.pNext = NULL;
    wait_info.flags = 0;
    wait_info.semaphoreCount = 1;
    wait_info.pSemaphores = &waiting_fence->u.vk_semaphore;
    wait_info.pValues = &waiting_fence->value;

    if (device->vk_info.NV_device_diagnostic_checkpoints)
    {
        /* Timeouts can report CPU history, but only device loss permits an NV query. */
        unsigned int n;
        for (n = 0; (vr = VK_CALL(vkWaitSemaphoresKHR(device->vk_device, &wait_info, 5000000000ull))) == VK_TIMEOUT; ++n)
        {
            uint64_t value;

            /* A reset may leave the wait returning only VK_TIMEOUT. Check
             * for removal reported by another thread or by a separate
             * status query. Never manufacture completion from a timeout. */
            if (d3d12_device_removed_reason(device) != S_OK)
                return;
            if (vk_procs->vkGetSemaphoreCounterValueKHR && VK_CALL(vkGetSemaphoreCounterValueKHR(
                    device->vk_device, waiting_fence->u.vk_semaphore, &value)) == VK_ERROR_DEVICE_LOST)
            {
                ERR("Timeline counter query reported device loss after wait timeout.\n");
                vr = VK_ERROR_DEVICE_LOST;
                break;
            }
            if (n == 2)
                vkd3d_device_report_fault(device, vr);
            if (vkd3d_recheck_retirement(worker))
            {
                vr = VK_ERROR_DEVICE_LOST;
                break;
            }
        }
    }
    else
        vr = VK_CALL(vkWaitSemaphoresKHR(device->vk_device, &wait_info, ~(uint64_t)0));
    if (vr == VK_TIMEOUT)
        return;
    if (vr != VK_SUCCESS)
    {
        ERR("Failed to wait for Vulkan timeline semaphore, vr %d.\n", vr);
        vkd3d_device_report_fault(device, vr);
        return;
    }

    TRACE("Signaling fence %p value %#"PRIx64".\n", waiting_fence->fence, waiting_fence->value);
    d3d12_fence_signal_timeline_semaphore(waiting_fence->fence, waiting_fence->value);
}

static void vkd3d_wait_for_gpu_fence(struct vkd3d_fence_worker *worker,
        const struct vkd3d_waiting_fence *waiting_fence)
{
    struct d3d12_device *device = worker->device;
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    HRESULT hr;
    int vr;

    if (d3d12_device_removed_reason(device) != S_OK)
    {
        VK_CALL(vkDestroyFence(device->vk_device, waiting_fence->u.vk_fence, NULL));
        return;
    }

    vr = VK_CALL(vkWaitForFences(device->vk_device, 1, &waiting_fence->u.vk_fence, VK_FALSE, ~(uint64_t)0));
    if (vr == VK_TIMEOUT)
        return;
    if (vr != VK_SUCCESS)
    {
        ERR("Failed to wait for Vulkan fence, vr %d.\n", vr);
        vkd3d_device_report_fault(device, vr);
        if (vr == VK_ERROR_DEVICE_LOST)
            VK_CALL(vkDestroyFence(device->vk_device, waiting_fence->u.vk_fence, NULL));
        return;
    }

    TRACE("Signaling fence %p value %#"PRIx64".\n", waiting_fence->fence, waiting_fence->value);
    if (FAILED(hr = d3d12_fence_signal(waiting_fence->fence, waiting_fence->value, waiting_fence->u.vk_fence, false)))
        ERR("Failed to signal d3d12 fence, hr %s.\n", debugstr_hresult(hr));

    vkd3d_queue_update_sequence_number(worker->owner->vkd3d_queue, waiting_fence->queue_sequence_number, device);
}

static void *vkd3d_fence_worker_main(void *arg)
{
    size_t old_fences_size, cur_fences_size = 0, cur_fence_count = 0;
    struct vkd3d_waiting_fence *old_fences, *cur_fences = NULL;
    struct vkd3d_fence_worker *worker = arg;
    unsigned int i;
    bool timeline;

    vkd3d_set_thread_name("vkd3d_fence");

    timeline = worker->device->vk_info.KHR_timeline_semaphore;

    for (;;)
    {
        vkd3d_mutex_lock(&worker->mutex);

        if (!worker->fence_count && !worker->should_exit)
            vkd3d_cond_wait(&worker->cond, &worker->mutex);

        if (worker->should_exit)
        {
            vkd3d_mutex_unlock(&worker->mutex);
            break;
        }

        old_fences_size = cur_fences_size;
        old_fences = cur_fences;

        cur_fence_count = worker->fence_count;
        cur_fences_size = worker->fences_size;
        cur_fences = worker->fences;

        worker->fence_count = 0;
        worker->fences_size = old_fences_size;
        worker->fences = old_fences;

        vkd3d_mutex_unlock(&worker->mutex);

        for (i = 0; i < cur_fence_count; ++i)
        {
            if (timeline)
                vkd3d_wait_for_gpu_timeline_semaphore(worker, &cur_fences[i]);
            else
                vkd3d_wait_for_gpu_fence(worker, &cur_fences[i]);
            d3d12_fence_decref(cur_fences[i].fence);
        }
    }

    vkd3d_free(cur_fences);
    return NULL;
}

static HRESULT vkd3d_fence_worker_start(struct vkd3d_fence_worker *worker,
        struct d3d12_command_queue *owner, struct d3d12_device *device)
{
    HRESULT hr;

    TRACE("worker %p.\n", worker);

    worker->should_exit = false;
    worker->owner = owner;
    worker->device = device;

    worker->fence_count = 0;
    worker->fences = NULL;
    worker->fences_size = 0;

    vkd3d_mutex_init(&worker->mutex);

    vkd3d_cond_init(&worker->cond);

    if (FAILED(hr = vkd3d_create_thread(device->vkd3d_instance,
            vkd3d_fence_worker_main, worker, &worker->thread)))
    {
        vkd3d_mutex_destroy(&worker->mutex);
        vkd3d_cond_destroy(&worker->cond);
    }

    return hr;
}

static HRESULT vkd3d_fence_worker_stop(struct vkd3d_fence_worker *worker,
        struct d3d12_device *device)
{
    unsigned int i;
    HRESULT hr;

    TRACE("worker %p.\n", worker);

    vkd3d_mutex_lock(&worker->mutex);

    worker->should_exit = true;
    vkd3d_cond_signal(&worker->cond);

    vkd3d_mutex_unlock(&worker->mutex);

    if (FAILED(hr = vkd3d_join_thread(device->vkd3d_instance, &worker->thread)))
        return hr;

    vkd3d_mutex_destroy(&worker->mutex);
    vkd3d_cond_destroy(&worker->cond);

    for (i = 0; i < worker->fence_count; ++i)
        d3d12_fence_decref(worker->fences[i].fence);

    vkd3d_free(worker->fences);

    return S_OK;
}

static const struct d3d12_root_parameter *root_signature_get_parameter(
        const struct d3d12_root_signature *root_signature, unsigned int index)
{
    VKD3D_ASSERT(index < root_signature->parameter_count);
    return &root_signature->parameters[index];
}

static const struct d3d12_root_descriptor_table *root_signature_get_descriptor_table(
        const struct d3d12_root_signature *root_signature, unsigned int index)
{
    const struct d3d12_root_parameter *p = root_signature_get_parameter(root_signature, index);
    VKD3D_ASSERT(p->parameter_type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE);
    return &p->u.descriptor_table;
}

static const struct d3d12_root_constant *root_signature_get_32bit_constants(
        const struct d3d12_root_signature *root_signature, unsigned int index)
{
    const struct d3d12_root_parameter *p = root_signature_get_parameter(root_signature, index);
    VKD3D_ASSERT(p->parameter_type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS);
    return &p->u.constant;
}

static const struct d3d12_root_parameter *root_signature_get_root_descriptor(
        const struct d3d12_root_signature *root_signature, unsigned int index)
{
    const struct d3d12_root_parameter *p = root_signature_get_parameter(root_signature, index);
    VKD3D_ASSERT(p->parameter_type == D3D12_ROOT_PARAMETER_TYPE_CBV
        || p->parameter_type == D3D12_ROOT_PARAMETER_TYPE_SRV
        || p->parameter_type == D3D12_ROOT_PARAMETER_TYPE_UAV);
    return p;
}

/* ID3D12Fence */
static struct d3d12_fence *impl_from_ID3D12Fence1(ID3D12Fence1 *iface)
{
    return CONTAINING_RECORD(iface, struct d3d12_fence, ID3D12Fence1_iface);
}

static VkResult d3d12_fence_create_vk_fence(struct d3d12_fence *fence, VkFence *vk_fence)
{
    const struct vkd3d_vk_device_procs *vk_procs;
    struct d3d12_device *device = fence->device;
    VkFenceCreateInfo fence_info;
    unsigned int i;
    VkResult vr;

    *vk_fence = VK_NULL_HANDLE;

    vkd3d_mutex_lock(&fence->mutex);

    for (i = 0; i < ARRAY_SIZE(fence->old_vk_fences); ++i)
    {
        if ((*vk_fence = fence->old_vk_fences[i]))
        {
            fence->old_vk_fences[i] = VK_NULL_HANDLE;
            break;
        }
    }

    vkd3d_mutex_unlock(&fence->mutex);

    if (*vk_fence)
        return VK_SUCCESS;

    vk_procs = &device->vk_procs;

    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fence_info.pNext = NULL;
    fence_info.flags = 0;
    if ((vr = VK_CALL(vkCreateFence(device->vk_device, &fence_info, NULL, vk_fence))) < 0)
    {
        WARN("Failed to create Vulkan fence, vr %d.\n", vr);
        *vk_fence = VK_NULL_HANDLE;
    }

    return vr;
}

static void d3d12_fence_garbage_collect_vk_semaphores_locked(struct d3d12_fence *fence,
        bool destroy_all)
{
    struct d3d12_device *device = fence->device;
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    struct vkd3d_signaled_semaphore *current;
    unsigned int i, semaphore_count;

    semaphore_count = fence->semaphore_count;
    if (!destroy_all && semaphore_count < VKD3D_MAX_VK_SYNC_OBJECTS)
        return;

    i = 0;
    while (i < fence->semaphore_count)
    {
        if (!destroy_all && fence->semaphore_count < VKD3D_MAX_VK_SYNC_OBJECTS)
            break;

        current = &fence->semaphores[i];
        /* The semaphore doesn't have a pending signal operation if the fence
         * was signaled. */
        if ((current->u.binary.vk_fence || current->u.binary.is_acquired) && !destroy_all)
        {
            ++i;
            continue;
        }

        if (current->u.binary.vk_fence)
            WARN("Destroying potentially pending semaphore.\n");
        VKD3D_ASSERT(!current->u.binary.is_acquired);

        VK_CALL(vkDestroySemaphore(device->vk_device, current->u.binary.vk_semaphore, NULL));
        fence->semaphores[i] = fence->semaphores[--fence->semaphore_count];
    }

    if (semaphore_count != fence->semaphore_count)
        TRACE("Destroyed %u Vulkan semaphores.\n", semaphore_count - fence->semaphore_count);
}

static void d3d12_fence_destroy_vk_objects(struct d3d12_fence *fence)
{
    const struct vkd3d_vk_device_procs *vk_procs;
    struct d3d12_device *device = fence->device;
    unsigned int i;

    vkd3d_mutex_lock(&fence->mutex);

    vk_procs = &device->vk_procs;

    for (i = 0; i < ARRAY_SIZE(fence->old_vk_fences); ++i)
    {
        if (fence->old_vk_fences[i])
            VK_CALL(vkDestroyFence(device->vk_device, fence->old_vk_fences[i], NULL));
        fence->old_vk_fences[i] = VK_NULL_HANDLE;
    }

    if (!device->vk_info.KHR_timeline_semaphore)
        d3d12_fence_garbage_collect_vk_semaphores_locked(fence, true);
    VK_CALL(vkDestroySemaphore(device->vk_device, fence->timeline_semaphore, NULL));

    vkd3d_mutex_unlock(&fence->mutex);
}

static struct vkd3d_signaled_semaphore *d3d12_fence_acquire_vk_semaphore_locked(struct d3d12_fence *fence,
        uint64_t value, uint64_t *completed_value)
{
    struct vkd3d_signaled_semaphore *semaphore;
    struct vkd3d_signaled_semaphore *current;
    uint64_t semaphore_value;
    unsigned int i;

    TRACE("fence %p, value %#"PRIx64".\n", fence, value);

    semaphore = NULL;
    semaphore_value = ~(uint64_t)0;

    for (i = 0; i < fence->semaphore_count; ++i)
    {
        current = &fence->semaphores[i];
        /* Prefer a semaphore with the smallest value. */
        if (!current->u.binary.is_acquired && current->value >= value && semaphore_value >= current->value)
        {
            semaphore = current;
            semaphore_value = current->value;
        }
        if (semaphore_value == value)
            break;
    }

    if (semaphore)
        semaphore->u.binary.is_acquired = true;

    *completed_value = fence->value;

    return semaphore;
}

static void d3d12_fence_remove_vk_semaphore(struct d3d12_fence *fence, struct vkd3d_signaled_semaphore *semaphore)
{
    vkd3d_mutex_lock(&fence->mutex);

    VKD3D_ASSERT(semaphore->u.binary.is_acquired);

    *semaphore = fence->semaphores[--fence->semaphore_count];

    vkd3d_mutex_unlock(&fence->mutex);
}

static void d3d12_fence_release_vk_semaphore(struct d3d12_fence *fence, struct vkd3d_signaled_semaphore *semaphore)
{
    vkd3d_mutex_lock(&fence->mutex);

    VKD3D_ASSERT(semaphore->u.binary.is_acquired);
    semaphore->u.binary.is_acquired = false;

    vkd3d_mutex_unlock(&fence->mutex);
}

static void d3d12_fence_update_pending_value_locked(struct d3d12_fence *fence)
{
    uint64_t new_max_pending_value;
    unsigned int i;

    for (i = 0, new_max_pending_value = 0; i < fence->semaphore_count; ++i)
        new_max_pending_value = max(fence->semaphores[i].value, new_max_pending_value);

    fence->max_pending_value = max(fence->value, new_max_pending_value);
}

static HRESULT d3d12_fence_update_pending_value(struct d3d12_fence *fence)
{
    vkd3d_mutex_lock(&fence->mutex);

    d3d12_fence_update_pending_value_locked(fence);

    vkd3d_mutex_unlock(&fence->mutex);

    return S_OK;
}

static HRESULT d3d12_command_queue_record_as_blocked(struct d3d12_command_queue *command_queue)
{
    struct d3d12_device *device = command_queue->device;
    HRESULT hr = S_OK;

    vkd3d_mutex_lock(&device->blocked_queues_mutex);

    if (device->blocked_queue_count < ARRAY_SIZE(device->blocked_queues))
    {
        device->blocked_queues[device->blocked_queue_count++] = command_queue;
    }
    else
    {
        WARN("Failed to add blocked command queue %p to device %p.\n", command_queue, device);
        hr = E_FAIL;
    }

    vkd3d_mutex_unlock(&device->blocked_queues_mutex);
    return hr;
}

static HRESULT d3d12_device_flush_blocked_queues_once(struct d3d12_device *device, bool *flushed_any)
{
    struct d3d12_command_queue *blocked_queues[VKD3D_MAX_DEVICE_BLOCKED_QUEUES];
    unsigned int i, blocked_queue_count;
    HRESULT hr = S_OK;

    *flushed_any = false;

    vkd3d_mutex_lock(&device->blocked_queues_mutex);

    /* Flush any ops unblocked by a new pending value. These cannot be
     * flushed while holding blocked_queue_mutex, so move the queue
     * pointers to a local array. */
    blocked_queue_count = device->blocked_queue_count;
    memcpy(blocked_queues, device->blocked_queues, blocked_queue_count * sizeof(blocked_queues[0]));
    device->blocked_queue_count = 0;

    vkd3d_mutex_unlock(&device->blocked_queues_mutex);

    for (i = 0; i < blocked_queue_count; ++i)
    {
        HRESULT new_hr;

        new_hr = d3d12_command_queue_flush_ops(blocked_queues[i], flushed_any);

        if (SUCCEEDED(hr))
            hr = new_hr;
    }

    return hr;
}

static HRESULT d3d12_device_flush_blocked_queues(struct d3d12_device *device)
{
    bool flushed_any;
    HRESULT hr;

    /* Executing an op on one queue may unblock another, so repeat until nothing is flushed. */
    do
    {
        if (FAILED(hr = d3d12_device_flush_blocked_queues_once(device, &flushed_any)))
            return hr;
    }
    while (flushed_any);

    return S_OK;
}

static HRESULT d3d12_fence_add_vk_semaphore(struct d3d12_fence *fence, VkSemaphore vk_semaphore,
        VkFence vk_fence, uint64_t value, const struct vkd3d_queue *signalling_queue)
{
    struct vkd3d_signaled_semaphore *semaphore;

    TRACE("fence %p, value %#"PRIx64".\n", fence, value);

    vkd3d_mutex_lock(&fence->mutex);

    d3d12_fence_garbage_collect_vk_semaphores_locked(fence, false);

    if (!vkd3d_array_reserve((void**)&fence->semaphores, &fence->semaphores_size,
            fence->semaphore_count + 1, sizeof(*fence->semaphores)))
    {
        ERR("Failed to add semaphore.\n");
        vkd3d_mutex_unlock(&fence->mutex);
        return E_OUTOFMEMORY;
    }

    semaphore = &fence->semaphores[fence->semaphore_count++];
    semaphore->value = value;
    semaphore->u.binary.vk_semaphore = vk_semaphore;
    semaphore->u.binary.vk_fence = vk_fence;
    semaphore->u.binary.is_acquired = false;
    semaphore->signalling_queue = signalling_queue;

    d3d12_fence_update_pending_value_locked(fence);

    vkd3d_mutex_unlock(&fence->mutex);

    return d3d12_device_flush_blocked_queues(fence->device);
}

static void d3d12_fence_signal_external_events_locked(struct d3d12_fence *fence)
{
    unsigned int i, j;

    for (i = 0, j = 0; i < fence->event_count; ++i)
    {
        struct vkd3d_waiting_event *current = &fence->events[i];

        if (current->value <= fence->value || FAILED(d3d12_device_removed_reason(fence->device)))
        {
            current->signal(current->event);
            continue;
        }

        if (i != j)
            fence->events[j] = *current;
        ++j;
    }

    fence->event_count = j;
}

void d3d12_device_notify_fences(struct d3d12_device *device)
{
    struct d3d12_fence *fence;

    /* Registration and destruction take only fences_mutex. Event registration
     * rechecks removal under the fence lock, including on newly created fences.
     * Do not advance the real timeline or retire work which did not complete. */
    vkd3d_mutex_lock(&device->fences_mutex);
    LIST_FOR_EACH_ENTRY(fence, &device->fences, struct d3d12_fence, device_entry)
    {
        vkd3d_mutex_lock(&fence->mutex);
        d3d12_fence_signal_external_events_locked(fence);
        vkd3d_mutex_unlock(&fence->mutex);
    }
    vkd3d_mutex_unlock(&device->fences_mutex);
}

static HRESULT d3d12_fence_signal(struct d3d12_fence *fence, uint64_t value, VkFence vk_fence, bool on_cpu)
{
    struct d3d12_device *device = fence->device;
    struct vkd3d_signaled_semaphore *current;
    unsigned int i;

    vkd3d_mutex_lock(&fence->mutex);

    fence->value = value;

    d3d12_fence_signal_external_events_locked(fence);

    if (vk_fence)
    {
        const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;

        for (i = 0; i < fence->semaphore_count; ++i)
        {
            current = &fence->semaphores[i];
            if (current->u.binary.vk_fence == vk_fence)
                current->u.binary.vk_fence = VK_NULL_HANDLE;
        }

        for (i = 0; i < ARRAY_SIZE(fence->old_vk_fences); ++i)
        {
            if (fence->old_vk_fences[i] == VK_NULL_HANDLE)
            {
                fence->old_vk_fences[i] = vk_fence;
                VK_CALL(vkResetFences(device->vk_device, 1, &vk_fence));
                vk_fence = VK_NULL_HANDLE;
                break;
            }
        }
        if (vk_fence)
            VK_CALL(vkDestroyFence(device->vk_device, vk_fence, NULL));
    }

    d3d12_fence_update_pending_value_locked(fence);

    vkd3d_mutex_unlock(&fence->mutex);

    return on_cpu ? d3d12_device_flush_blocked_queues(device) : S_OK;
}

static uint64_t d3d12_fence_add_pending_timeline_signal(struct d3d12_fence *fence, uint64_t virtual_value,
        const struct vkd3d_queue *signalling_queue)
{
    struct vkd3d_signaled_semaphore *semaphore;

    vkd3d_mutex_lock(&fence->mutex);

    if (!vkd3d_array_reserve((void **)&fence->semaphores, &fence->semaphores_size,
            fence->semaphore_count + 1, sizeof(*fence->semaphores)))
    {
        vkd3d_mutex_unlock(&fence->mutex);
        return 0;
    }

    {
        uint64_t timeline_value;

        semaphore = &fence->semaphores[fence->semaphore_count++];
        semaphore->value = virtual_value;
        /* Capture under the lock: a concurrent signal may bump pending_timeline_value after we unlock. */
        semaphore->u.timeline_value = timeline_value = ++fence->pending_timeline_value;
        semaphore->signalling_queue = signalling_queue;

        vkd3d_mutex_unlock(&fence->mutex);

        return timeline_value;
    }
}

static void d3d12_fence_discard_timeline_signal(struct d3d12_fence *fence, uint64_t timeline_value)
{
    unsigned int i;

    vkd3d_mutex_lock(&fence->mutex);
    for (i = 0; i < fence->semaphore_count; ++i)
    {
        if (fence->semaphores[i].u.timeline_value != timeline_value)
            continue;
        --fence->semaphore_count;
        memmove(fence->semaphores + i, fence->semaphores + i + 1,
                (fence->semaphore_count - i) * sizeof(*fence->semaphores));
        d3d12_fence_update_pending_value_locked(fence);
        break;
    }
    vkd3d_mutex_unlock(&fence->mutex);
}

static uint64_t d3d12_fence_get_timeline_wait_value_locked(struct d3d12_fence *fence, uint64_t virtual_value)
{
    uint64_t target_timeline_value = UINT64_MAX;
    unsigned int i;

    /* Find the smallest physical value which is at least the virtual value. */
    for (i = 0; i < fence->semaphore_count; ++i)
    {
        if (virtual_value <= fence->semaphores[i].value)
            target_timeline_value = min(target_timeline_value, fence->semaphores[i].u.timeline_value);
    }

    /* No timeline value will be found if it was already signaled on the GPU and handled in
     * the worker thread. A wait must still be emitted as a barrier against command re-ordering. */
    return (target_timeline_value == UINT64_MAX) ? 0 : target_timeline_value;
}

static void d3d12_fence_signal_timeline_semaphore(struct d3d12_fence *fence, uint64_t timeline_value)
{
    bool did_signal;
    unsigned int i;

    vkd3d_mutex_lock(&fence->mutex);

    /* With multiple fence workers, it is possible that signal calls are out of
     * order. The physical value itself is monotonic, but we need to make sure
     * that all signals happen in correct order if there are fence rewinds.
     * We don't expect the loop to run more than once, but there might be
     * extreme edge cases where we signal 2 or more. */
    while (fence->timeline_value < timeline_value)
    {
        ++fence->timeline_value;
        did_signal = false;

        for (i = 0; i < fence->semaphore_count; ++i)
        {
            if (fence->timeline_value == fence->semaphores[i].u.timeline_value)
            {
                fence->value = fence->semaphores[i].value;
                d3d12_fence_signal_external_events_locked(fence);
                fence->semaphores[i] = fence->semaphores[--fence->semaphore_count];
                did_signal = true;
                break;
            }
        }

        if (!did_signal)
            FIXME("Did not signal a virtual value.\n");
    }

    /* If a rewind remains queued, the virtual value deleted above may be
     * greater than any pending value, so update the max pending value. */
    d3d12_fence_update_pending_value_locked(fence);

    vkd3d_mutex_unlock(&fence->mutex);
}

static HRESULT STDMETHODCALLTYPE d3d12_fence_QueryInterface(ID3D12Fence1 *iface,
        REFIID riid, void **object)
{
    TRACE("iface %p, riid %s, object %p.\n", iface, debugstr_guid(riid), object);

    if (IsEqualGUID(riid, &IID_ID3D12Fence1)
            || IsEqualGUID(riid, &IID_ID3D12Fence)
            || IsEqualGUID(riid, &IID_ID3D12Pageable)
            || IsEqualGUID(riid, &IID_ID3D12DeviceChild)
            || IsEqualGUID(riid, &IID_ID3D12Object)
            || IsEqualGUID(riid, &IID_IUnknown))
    {
        ID3D12Fence1_AddRef(iface);
        *object = iface;
        return S_OK;
    }

    WARN("%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid(riid));

    *object = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE d3d12_fence_AddRef(ID3D12Fence1 *iface)
{
    struct d3d12_fence *fence = impl_from_ID3D12Fence1(iface);
    unsigned int refcount = vkd3d_atomic_increment_u32(&fence->refcount);

    TRACE("%p increasing refcount to %u.\n", fence, refcount);

    return refcount;
}

static void d3d12_fence_incref(struct d3d12_fence *fence)
{
    vkd3d_atomic_increment_u32(&fence->internal_refcount);
}

static ULONG STDMETHODCALLTYPE d3d12_fence_Release(ID3D12Fence1 *iface)
{
    struct d3d12_fence *fence = impl_from_ID3D12Fence1(iface);
    unsigned int refcount = vkd3d_atomic_decrement_u32(&fence->refcount);

    TRACE("%p decreasing refcount to %u.\n", fence, refcount);

    if (!refcount)
        d3d12_fence_decref(fence);

    return refcount;
}

static void d3d12_fence_decref(struct d3d12_fence *fence)
{
    struct vkd3d_waiting_event *e;
    struct d3d12_device *device;
    size_t i;

    if (vkd3d_atomic_decrement_u32(&fence->internal_refcount))
        return;

    device = fence->device;

    vkd3d_mutex_lock(&device->fences_mutex);
    list_remove(&fence->device_entry);
    vkd3d_mutex_unlock(&device->fences_mutex);

    vkd3d_private_store_destroy(&fence->private_store);

    d3d12_fence_destroy_vk_objects(fence);

    for (i = 0; i < fence->event_count; ++i)
    {
        e = &fence->events[i];
        if (e->cleanup)
            e->cleanup(e->event);
    }
    vkd3d_free(fence->events);
    vkd3d_free(fence->semaphores);
    vkd3d_mutex_destroy(&fence->mutex);
    vkd3d_free(fence);

    d3d12_device_release(device);
}

static HRESULT STDMETHODCALLTYPE d3d12_fence_GetPrivateData(ID3D12Fence1 *iface,
        REFGUID guid, UINT *data_size, void *data)
{
    struct d3d12_fence *fence = impl_from_ID3D12Fence1(iface);

    TRACE("iface %p, guid %s, data_size %p, data %p.\n",
            iface, debugstr_guid(guid), data_size, data);

    return vkd3d_get_private_data(&fence->private_store, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_fence_SetPrivateData(ID3D12Fence1 *iface,
        REFGUID guid, UINT data_size, const void *data)
{
    struct d3d12_fence *fence = impl_from_ID3D12Fence1(iface);

    TRACE("iface %p, guid %s, data_size %u, data %p.\n",
            iface, debugstr_guid(guid), data_size, data);

    return vkd3d_set_private_data(&fence->private_store, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_fence_SetPrivateDataInterface(ID3D12Fence1 *iface,
        REFGUID guid, const IUnknown *data)
{
    struct d3d12_fence *fence = impl_from_ID3D12Fence1(iface);

    TRACE("iface %p, guid %s, data %p.\n", iface, debugstr_guid(guid), data);

    return vkd3d_set_private_data_interface(&fence->private_store, guid, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_fence_SetName(ID3D12Fence1 *iface, const WCHAR *name)
{
    struct d3d12_fence *fence = impl_from_ID3D12Fence1(iface);

    TRACE("iface %p, name %s.\n", iface, debugstr_w(name, fence->device->wchar_size));

    return name ? S_OK : E_INVALIDARG;
}

static HRESULT STDMETHODCALLTYPE d3d12_fence_GetDevice(ID3D12Fence1 *iface, REFIID iid, void **device)
{
    struct d3d12_fence *fence = impl_from_ID3D12Fence1(iface);

    TRACE("iface %p, iid %s, device %p.\n", iface, debugstr_guid(iid), device);

    return d3d12_device_query_interface(fence->device, iid, device);
}

static UINT64 STDMETHODCALLTYPE d3d12_fence_GetCompletedValue(ID3D12Fence1 *iface)
{
    struct d3d12_fence *fence = impl_from_ID3D12Fence1(iface);
    uint64_t completed_value;

    TRACE("iface %p.\n", iface);

    vkd3d_mutex_lock(&fence->mutex);
    completed_value = FAILED(d3d12_device_removed_reason(fence->device)) ? UINT64_MAX : fence->value;
    vkd3d_mutex_unlock(&fence->mutex);
    return completed_value;
}

bool d3d12_fence_add_waiting_event(struct d3d12_fence *fence, HANDLE event,
        PFN_vkd3d_waiting_event_cleanup cleanup, PFN_vkd3d_signal_event signal, uint64_t value)
{
    struct vkd3d_waiting_event *e;

    if (!vkd3d_array_reserve((void **)&fence->events, &fence->events_size,
            fence->event_count + 1, sizeof(*fence->events)))
        return false;

    e = &fence->events[fence->event_count++];
    e->event = event;
    e->cleanup = cleanup;
    e->signal = signal;
    e->value = value;

    return true;
}

HRESULT vkd3d_fence_set_completion_callback(ID3D12Fence *iface, uint64_t value,
        HANDLE data, PFN_vkd3d_signal_event callback, BOOL enable)
{
    ID3D12Fence1 *iface1 = (ID3D12Fence1 *)iface;
    struct d3d12_fence *fence;
    HRESULT hr = S_OK;
    size_t i;

    if (!iface1 || iface1->lpVtbl != &d3d12_fence_vtbl || !callback || !data) return E_INVALIDARG;
    fence = impl_from_ID3D12Fence1(iface1);
    vkd3d_mutex_lock(&fence->mutex);
    if (enable)
    {
        if (value <= fence->value || FAILED(d3d12_device_removed_reason(fence->device)))
            hr = S_FALSE;
        else if (!d3d12_fence_add_waiting_event(fence, data, NULL, callback, value))
            hr = E_OUTOFMEMORY;
    }
    else
    {
        for (i = 0; i < fence->event_count; ++i)
        {
            struct vkd3d_waiting_event *entry = &fence->events[i];

            if (entry->event != data || entry->signal != callback) continue;
            --fence->event_count;
            memmove(entry, entry + 1, (fence->event_count - i) * sizeof(*entry));
            break;
        }
    }
    vkd3d_mutex_unlock(&fence->mutex);
    return hr;
}

static HRESULT STDMETHODCALLTYPE d3d12_fence_SetEventOnCompletion(ID3D12Fence1 *iface,
        UINT64 value, HANDLE event)
{
    struct d3d12_fence *fence = impl_from_ID3D12Fence1(iface);
    struct vkd3d_null_event null_event;
    PFN_vkd3d_signal_event signal;
    unsigned int i;

    TRACE("iface %p, value %#"PRIx64", event %p.\n", iface, value, event);

    vkd3d_mutex_lock(&fence->mutex);

    if (value <= fence->value || FAILED(d3d12_device_removed_reason(fence->device)))
    {
        if (event)
            fence->device->signal_event(event);
        vkd3d_mutex_unlock(&fence->mutex);
        return S_OK;
    }

    for (i = 0; i < fence->event_count; ++i)
    {
        struct vkd3d_waiting_event *current = &fence->events[i];
        if (current->value == value && current->event == event)
        {
            WARN("Event completion for (%p, %#"PRIx64") is already in the list.\n",
                    event, value);
            vkd3d_mutex_unlock(&fence->mutex);
            return S_OK;
        }
    }

    signal = fence->device->signal_event;
    if (!event)
    {
        vkd3d_null_event_init(&null_event);
        event = &null_event;
        signal = vkd3d_signal_null_event;
    }

    if (!d3d12_fence_add_waiting_event(fence, event, NULL, signal, value))
    {
        WARN("Failed to add event.\n");
        vkd3d_mutex_unlock(&fence->mutex);
        return E_OUTOFMEMORY;
    }

    vkd3d_mutex_unlock(&fence->mutex);

    if (event == &null_event)
    {
        vkd3d_null_event_wait(&null_event);
        vkd3d_null_event_cleanup(&null_event);
    }

    return S_OK;
}

static HRESULT d3d12_fence_signal_cpu_timeline_semaphore(struct d3d12_fence *fence, uint64_t value)
{
    vkd3d_mutex_lock(&fence->mutex);

    fence->value = value;
    d3d12_fence_signal_external_events_locked(fence);
    d3d12_fence_update_pending_value_locked(fence);

    vkd3d_mutex_unlock(&fence->mutex);

    return d3d12_device_flush_blocked_queues(fence->device);
}

static HRESULT STDMETHODCALLTYPE d3d12_fence_Signal(ID3D12Fence1 *iface, UINT64 value)
{
    struct d3d12_fence *fence = impl_from_ID3D12Fence1(iface);

    TRACE("iface %p, value %#"PRIx64".\n", iface, value);

    if (fence->timeline_semaphore)
        return d3d12_fence_signal_cpu_timeline_semaphore(fence, value);
    return d3d12_fence_signal(fence, value, VK_NULL_HANDLE, true);
}

static D3D12_FENCE_FLAGS STDMETHODCALLTYPE d3d12_fence_GetCreationFlags(ID3D12Fence1 *iface)
{
    struct d3d12_fence *fence = impl_from_ID3D12Fence1(iface);

    TRACE("iface %p.\n", iface);

    return fence->flags;
}

static const struct ID3D12Fence1Vtbl d3d12_fence_vtbl =
{
    /* IUnknown methods */
    d3d12_fence_QueryInterface,
    d3d12_fence_AddRef,
    d3d12_fence_Release,
    /* ID3D12Object methods */
    d3d12_fence_GetPrivateData,
    d3d12_fence_SetPrivateData,
    d3d12_fence_SetPrivateDataInterface,
    d3d12_fence_SetName,
    /* ID3D12DeviceChild methods */
    d3d12_fence_GetDevice,
    /* ID3D12Fence methods */
    d3d12_fence_GetCompletedValue,
    d3d12_fence_SetEventOnCompletion,
    d3d12_fence_Signal,
    /* ID3D12Fence1 methods */
    d3d12_fence_GetCreationFlags,
};

struct d3d12_fence *unsafe_impl_from_ID3D12Fence(ID3D12Fence *iface)
{
    ID3D12Fence1 *iface1;

    if (!(iface1 = (ID3D12Fence1 *)iface))
        return NULL;
    VKD3D_ASSERT(iface1->lpVtbl == &d3d12_fence_vtbl);
    return impl_from_ID3D12Fence1(iface1);
}

static HRESULT d3d12_fence_init(struct d3d12_fence *fence, struct d3d12_device *device,
        UINT64 initial_value, D3D12_FENCE_FLAGS flags)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkResult vr;
    HRESULT hr;

    fence->ID3D12Fence1_iface.lpVtbl = &d3d12_fence_vtbl;
    fence->internal_refcount = 1;
    fence->refcount = 1;

    fence->value = initial_value;
    fence->max_pending_value = initial_value;

    vkd3d_mutex_init(&fence->mutex);

    if ((fence->flags = flags))
        FIXME("Ignoring flags %#x.\n", flags);

    fence->events = NULL;
    fence->events_size = 0;
    fence->event_count = 0;

    fence->timeline_semaphore = VK_NULL_HANDLE;
    fence->timeline_value = 0;
    fence->pending_timeline_value = 0;
    fence->last_waited_value = 0;
    if (device->vk_info.KHR_timeline_semaphore && (vr = vkd3d_create_timeline_semaphore(device, 0,
            &fence->timeline_semaphore)) < 0)
    {
        WARN("Failed to create timeline semaphore, vr %d.\n", vr);
        vkd3d_mutex_destroy(&fence->mutex);
        return hresult_from_vk_result(vr);
    }

    fence->semaphores = NULL;
    fence->semaphores_size = 0;
    fence->semaphore_count = 0;

    memset(fence->old_vk_fences, 0, sizeof(fence->old_vk_fences));

    if (FAILED(hr = vkd3d_private_store_init(&fence->private_store)))
    {
        VK_CALL(vkDestroySemaphore(device->vk_device, fence->timeline_semaphore, NULL));
        vkd3d_mutex_destroy(&fence->mutex);
        return hr;
    }

    d3d12_device_add_ref(fence->device = device);
    vkd3d_mutex_lock(&device->fences_mutex);
    list_add_tail(&device->fences, &fence->device_entry);
    vkd3d_mutex_unlock(&device->fences_mutex);

    return S_OK;
}

HRESULT d3d12_fence_create(struct d3d12_device *device,
        uint64_t initial_value, D3D12_FENCE_FLAGS flags, struct d3d12_fence **fence)
{
    struct d3d12_fence *object;

    if (!(object = vkd3d_malloc(sizeof(*object))))
        return E_OUTOFMEMORY;

    d3d12_fence_init(object, device, initial_value, flags);

    TRACE("Created fence %p.\n", object);

    *fence = object;

    return S_OK;
}

VkResult vkd3d_create_timeline_semaphore(const struct d3d12_device *device, uint64_t initial_value,
        VkSemaphore *timeline_semaphore)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkSemaphoreTypeCreateInfoKHR type_info;
    VkSemaphoreCreateInfo info;

    info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    info.pNext = &type_info;
    info.flags = 0;

    type_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO_KHR;
    type_info.pNext = NULL;
    type_info.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE_KHR;
    type_info.initialValue = initial_value;

    return VK_CALL(vkCreateSemaphore(device->vk_device, &info, NULL, timeline_semaphore));
}

static void vkd3d_vk_descriptor_pool_array_cleanup(struct vkd3d_vk_descriptor_pool_array *array)
{
    vkd3d_free(array->pools);
}

static void vkd3d_vk_descriptor_pool_array_init(struct vkd3d_vk_descriptor_pool_array *array)
{
    memset(array, 0, sizeof(*array));
}

static bool vkd3d_vk_descriptor_pool_array_push_array(struct vkd3d_vk_descriptor_pool_array *array,
        const struct vkd3d_vk_descriptor_pool *pools, size_t count)
{
    if (!vkd3d_array_reserve((void **)&array->pools, &array->capacity, array->count + count, sizeof(*array->pools)))
        return false;

    memcpy(&array->pools[array->count], pools, count * sizeof(*pools));
    array->count += count;

    return true;
}

static bool vkd3d_vk_descriptor_pool_array_push(struct vkd3d_vk_descriptor_pool_array *array,
        unsigned int descriptor_count, VkDescriptorPool vk_pool)
{
    struct vkd3d_vk_descriptor_pool pool =
    {
        .descriptor_count = descriptor_count,
        .vk_pool = vk_pool,
    };

    return vkd3d_vk_descriptor_pool_array_push_array(array, &pool, 1);
}

static VkDescriptorPool vkd3d_vk_descriptor_pool_array_find(struct vkd3d_vk_descriptor_pool_array *array,
        unsigned int *descriptor_count)
{
    VkDescriptorPool vk_pool;
    size_t i;

    for (i = 0; i < array->count; ++i)
    {
        if (array->pools[i].descriptor_count >= *descriptor_count)
        {
            *descriptor_count = array->pools[i].descriptor_count;
            vk_pool = array->pools[i].vk_pool;
            array->pools[i] = array->pools[--array->count];

            return vk_pool;
        }
    }

    return VK_NULL_HANDLE;
}

static void vkd3d_vk_descriptor_pool_array_destroy_pools(struct vkd3d_vk_descriptor_pool_array *array,
        const struct d3d12_device *device)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    size_t i;

    for (i = 0; i < array->count; ++i)
    {
        VK_CALL(vkDestroyDescriptorPool(device->vk_device, array->pools[i].vk_pool, NULL));
    }
    array->count = 0;
}

/* Command buffers */
/* A closed list can outlive its allocator. Keep only the published
 * generation alive so it cannot submit a recycled command buffer. */
struct d3d12_command_allocator_state
{
    uint32_t refcount;
    uint64_t generation;
};

static void d3d12_command_allocator_state_release(struct d3d12_command_allocator_state *state)
{
    if (state && !vkd3d_atomic_decrement_u32(&state->refcount))
        vkd3d_free(state);
}

static void d3d12_command_list_mark_as_invalid(struct d3d12_command_list *list,
        const char *message, ...)
{
    va_list args;

    va_start(args, message);
    WARN("Command list %p is invalid: \"%s\".\n", list, vkd3d_dbg_vsprintf(message, args));
    va_end(args);

    list->is_valid = false;
}

static HRESULT d3d12_command_list_begin_command_buffer(struct d3d12_command_list *list, VkCommandBuffer buffer)
{
    struct d3d12_device *device = list->device;
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkCommandBufferBeginInfo begin_info;
    VkResult vr;

    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin_info.pNext = NULL;
    /* D3D12 lets a closed command list be executed again (also several times in one ExecuteCommandLists, as
     * Scarlett titles do) while a previous execution is still pending; Vulkan requires SIMULTANEOUS_USE for that
     * (VUID-vkQueueSubmit-pCommandBuffers-00071), otherwise behaviour is undefined (GPU hangs on NVIDIA). */
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
    begin_info.pInheritanceInfo = NULL;

    if ((vr = VK_CALL(vkBeginCommandBuffer(buffer, &begin_info))) < 0)
    {
        WARN("Failed to begin command buffer, vr %d.\n", vr);
        return hresult_from_vk_result(vr);
    }
    extern void vkd3d_xfer_diag_begin_cb(VkCommandBuffer cb);
    vkd3d_xfer_diag_begin_cb(buffer);

    if (device->queue_checkpoints)
    {
        if (device->checkpoint_ops)
            CONTAINING_RECORD(list, struct vkd3d_checkpoint_list, list)->count = 0;
        list->checkpoint_operations = 0;
        do
            list->checkpoint_id = (uintptr_t)vkd3d_atomic_increment_u64(&device->checkpoint_serial)
                    << (device->checkpoint_ops ? VKD3D_CHECKPOINT_SHIFT : 1);
        while (!list->checkpoint_id);
        VK_CALL(vkCmdSetCheckpointNV(buffer, (const void *)list->checkpoint_id));
    }
    list->vk_command_buffer = buffer;
    list->is_recording = true;
    list->is_valid = true;
    list->upload_pre_barrier = false;

    return S_OK;
}

static HRESULT d3d12_command_allocator_allocate_command_buffer(struct d3d12_command_allocator *allocator,
        struct d3d12_command_list *list)
{
    struct d3d12_device *device = allocator->device;
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkCommandBuffer buffer;
    size_t index;
    HRESULT hr;

    TRACE("allocator %p, list %p.\n", allocator, list);

    vkd3d_mutex_lock(&allocator->mutex);

    if (allocator->current_command_list)
    {
        vkd3d_mutex_unlock(&allocator->mutex);
        WARN("Command allocator is already in use.\n");
        return E_INVALIDARG;
    }

    index = allocator->recorded_command_buffer_count;
    if (index == allocator->command_buffer_count)
    {
        VkCommandBufferAllocateInfo command_buffer_info;
        VkResult vr;

        if (!vkd3d_array_reserve((void **)&allocator->command_buffers, &allocator->command_buffers_size,
                index + 1, sizeof(*allocator->command_buffers)))
        {
            vkd3d_mutex_unlock(&allocator->mutex);
            return E_OUTOFMEMORY;
        }

        command_buffer_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        command_buffer_info.pNext = NULL;
        command_buffer_info.commandPool = allocator->vk_command_pool;
        command_buffer_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        command_buffer_info.commandBufferCount = 1;

        if ((vr = VK_CALL(vkAllocateCommandBuffers(device->vk_device, &command_buffer_info,
                &allocator->command_buffers[index]))) < 0)
        {
            vkd3d_mutex_unlock(&allocator->mutex);
            WARN("Failed to allocate Vulkan command buffer, vr %d.\n", vr);
            return hresult_from_vk_result(vr);
        }
        ++allocator->command_buffer_count;
    }

    buffer = allocator->command_buffers[index];
    if (FAILED(hr = d3d12_command_list_begin_command_buffer(list, buffer)))
    {
        VK_CALL(vkFreeCommandBuffers(device->vk_device, allocator->vk_command_pool, 1, &buffer));
        --allocator->command_buffer_count;
        allocator->command_buffers[index] = allocator->command_buffers[allocator->command_buffer_count];
        vkd3d_mutex_unlock(&allocator->mutex);
        return hr;
    }

    ++allocator->recorded_command_buffer_count;
    list->vk_queue_flags = allocator->vk_queue_flags;
    allocator->current_command_list = list;
    list->allocator = allocator;
    if (list->allocator_state != allocator->state)
    {
        d3d12_command_allocator_state_release(list->allocator_state);
        list->allocator_state = allocator->state;
        vkd3d_atomic_increment_u32(&list->allocator_state->refcount);
    }
    list->allocator_generation = __atomic_load_n(&allocator->state->generation, __ATOMIC_ACQUIRE);

    vkd3d_mutex_unlock(&allocator->mutex);
    return S_OK;
}

static void d3d12_command_allocator_remove_command_list(struct d3d12_command_allocator *allocator,
        const struct d3d12_command_list *list)
{
    if (allocator->current_command_list == list)
        allocator->current_command_list = NULL;
}

static bool d3d12_command_allocator_add_render_pass(struct d3d12_command_allocator *allocator, VkRenderPass pass)
{
    if (!vkd3d_array_reserve((void **)&allocator->passes, &allocator->passes_size,
            allocator->pass_count + 1, sizeof(*allocator->passes)))
        return false;

    allocator->passes[allocator->pass_count++] = pass;

    return true;
}

static bool d3d12_command_allocator_add_framebuffer(struct d3d12_command_allocator *allocator,
        VkFramebuffer framebuffer)
{
    if (!vkd3d_array_reserve((void **)&allocator->framebuffers, &allocator->framebuffers_size,
            allocator->framebuffer_count + 1, sizeof(*allocator->framebuffers)))
        return false;

    allocator->framebuffers[allocator->framebuffer_count++] = framebuffer;

    return true;
}

static bool d3d12_command_allocator_add_view(struct d3d12_command_allocator *allocator,
        struct vkd3d_view *view)
{
    if (!vkd3d_array_reserve((void **)&allocator->views, &allocator->views_size,
            allocator->view_count + 1, sizeof(*allocator->views)))
        return false;

    vkd3d_view_incref(view);
    allocator->views[allocator->view_count++] = view;

    return true;
}

static bool d3d12_command_allocator_add_buffer_view(struct d3d12_command_allocator *allocator,
        VkBufferView view)
{
    if (!vkd3d_array_reserve((void **)&allocator->buffer_views, &allocator->buffer_views_size,
            allocator->buffer_view_count + 1, sizeof(*allocator->buffer_views)))
        return false;

    allocator->buffer_views[allocator->buffer_view_count++] = view;

    return true;
}

static bool d3d12_command_allocator_add_raw_image_view(struct d3d12_command_allocator *allocator,
        VkImageView view)
{
    if (!vkd3d_array_reserve((void **)&allocator->raw_image_views, &allocator->raw_image_views_size,
            allocator->raw_image_view_count + 1, sizeof(*allocator->raw_image_views)))
        return false;

    allocator->raw_image_views[allocator->raw_image_view_count++] = view;

    return true;
}

#define VKD3D_TRANSFER_POOL_MAX_BYTES (256ull << 20)

static bool d3d12_command_allocator_add_transfer_buffer(struct d3d12_command_allocator *allocator,
        const struct vkd3d_buffer *buffer)
{
    if (!vkd3d_array_reserve((void **)&allocator->transfer_buffers, &allocator->transfer_buffers_size,
            allocator->transfer_buffer_count + 1, sizeof(*allocator->transfer_buffers)))
        return false;

    allocator->transfer_buffers[allocator->transfer_buffer_count++] = *buffer;

    return true;
}

static VkDescriptorPool d3d12_command_allocator_allocate_descriptor_pool(
        struct d3d12_command_allocator *allocator, enum vkd3d_shader_descriptor_type descriptor_type,
        unsigned int descriptor_count, bool unbounded)
{
    struct d3d12_device *device = allocator->device;
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    struct VkDescriptorPoolCreateInfo pool_desc;
    VkDevice vk_device = device->vk_device;
    VkDescriptorPoolSize vk_pool_sizes[4];
    unsigned int pool_size, pool_limit;
    VkDescriptorPool vk_pool;
    VkResult vr;

    if (!(vk_pool = vkd3d_vk_descriptor_pool_array_find(&allocator->free_descriptor_pools[descriptor_type],
            &descriptor_count)))
    {
        pool_limit = device->vk_pool_limits[descriptor_type];

        if (descriptor_count > pool_limit)
        {
            if (!unbounded)
            {
                ERR("Descriptor count %u exceeds maximum pool size %u.\n", descriptor_count, pool_limit);
                return VK_NULL_HANDLE;
            }

            WARN("Clamping descriptor count %u to maximum pool size %u for unbounded allocation.\n",
                    descriptor_count, pool_limit);
            descriptor_count = pool_limit;
        }

        pool_size = allocator->vk_pool_sizes[descriptor_type];
        if (descriptor_count > pool_size)
        {
            pool_size = 1u << (vkd3d_log2i(descriptor_count - 1) + 1);
            pool_size = min(pool_limit, pool_size);
        }
        descriptor_count = pool_size;

        pool_desc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        pool_desc.pNext = NULL;
        pool_desc.flags = 0;
        pool_desc.maxSets = 512;
        pool_desc.pPoolSizes = vk_pool_sizes;

        if (allocator->device->use_vk_heaps)
        {
            /* SRV root descriptors. */
            vk_pool_sizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
            vk_pool_sizes[0].descriptorCount = descriptor_count;

            /* UAV root descriptors and UAV counters. */
            vk_pool_sizes[1].type = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
            vk_pool_sizes[1].descriptorCount = descriptor_count;

            /* CBV root descriptors. */
            vk_pool_sizes[2].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            vk_pool_sizes[2].descriptorCount = descriptor_count;

            /* Static samplers. */
            vk_pool_sizes[3].type = VK_DESCRIPTOR_TYPE_SAMPLER;
            vk_pool_sizes[3].descriptorCount = descriptor_count;

            pool_desc.poolSizeCount = 4;
        }
        else
        {
            vk_pool_sizes[0].type = vk_descriptor_type_from_vkd3d_descriptor_type(descriptor_type, true);
            vk_pool_sizes[0].descriptorCount = descriptor_count;

            vk_pool_sizes[1].type = vk_descriptor_type_from_vkd3d_descriptor_type(descriptor_type, false);
            vk_pool_sizes[1].descriptorCount = descriptor_count;

            pool_desc.poolSizeCount = 1 + (vk_pool_sizes[0].type != vk_pool_sizes[1].type);
        }

        if ((vr = VK_CALL(vkCreateDescriptorPool(vk_device, &pool_desc, NULL, &vk_pool))) < 0)
        {
            ERR("Failed to create descriptor pool, vr %d.\n", vr);
            return VK_NULL_HANDLE;
        }

        if (!unbounded || descriptor_count < pool_limit)
            allocator->vk_pool_sizes[descriptor_type] = min(pool_limit, descriptor_count * 2);
    }

    if (!(vkd3d_vk_descriptor_pool_array_push(&allocator->descriptor_pools[descriptor_type],
            descriptor_count, vk_pool)))
    {
        ERR("Failed to add descriptor pool.\n");
        VK_CALL(vkDestroyDescriptorPool(vk_device, vk_pool, NULL));
        return VK_NULL_HANDLE;
    }

    return vk_pool;
}

static VkDescriptorSet d3d12_command_allocator_allocate_descriptor_set(struct d3d12_command_allocator *allocator,
        enum vkd3d_shader_descriptor_type descriptor_type, unsigned int descriptor_count,
        VkDescriptorSetLayout vk_set_layout, unsigned int variable_binding_size, bool unbounded)
{
    struct d3d12_device *device = allocator->device;
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkDescriptorSetVariableDescriptorCountAllocateInfoEXT set_size;
    struct VkDescriptorSetAllocateInfo set_desc;
    VkDevice vk_device = device->vk_device;
    VkDescriptorSet vk_descriptor_set;
    VkResult vr;

    /* With Vulkan heaps we use just one descriptor pool. */
    if (device->use_vk_heaps)
        descriptor_type = 0;

    if (!allocator->vk_descriptor_pools[descriptor_type])
        allocator->vk_descriptor_pools[descriptor_type] = d3d12_command_allocator_allocate_descriptor_pool(allocator,
                descriptor_type, descriptor_count, unbounded);
    if (!allocator->vk_descriptor_pools[descriptor_type])
        return VK_NULL_HANDLE;

    set_desc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    set_desc.pNext = NULL;
    set_desc.descriptorPool = allocator->vk_descriptor_pools[descriptor_type];
    set_desc.descriptorSetCount = 1;
    set_desc.pSetLayouts = &vk_set_layout;
    if (unbounded)
    {
        set_desc.pNext = &set_size;
        set_size.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO_EXT;
        set_size.pNext = NULL;
        set_size.descriptorSetCount = 1;
        set_size.pDescriptorCounts = &variable_binding_size;
    }
    if ((vr = VK_CALL(vkAllocateDescriptorSets(vk_device, &set_desc, &vk_descriptor_set))) >= 0)
        return vk_descriptor_set;

    allocator->vk_descriptor_pools[descriptor_type] = VK_NULL_HANDLE;
    if (vr == VK_ERROR_FRAGMENTED_POOL || vr == VK_ERROR_OUT_OF_POOL_MEMORY_KHR)
        allocator->vk_descriptor_pools[descriptor_type] = d3d12_command_allocator_allocate_descriptor_pool(allocator,
                descriptor_type, descriptor_count, unbounded);
    if (!allocator->vk_descriptor_pools[descriptor_type])
    {
        ERR("Failed to allocate descriptor set, vr %d.\n", vr);
        return VK_NULL_HANDLE;
    }

    set_desc.descriptorPool = allocator->vk_descriptor_pools[descriptor_type];
    if ((vr = VK_CALL(vkAllocateDescriptorSets(vk_device, &set_desc, &vk_descriptor_set))) < 0)
    {
        FIXME("Failed to allocate descriptor set from a new pool, vr %d.\n", vr);
        return VK_NULL_HANDLE;
    }

    return vk_descriptor_set;
}

static void d3d12_command_list_allocator_destroyed(struct d3d12_command_list *list)
{
    TRACE("list %p.\n", list);

    list->allocator = NULL;
    list->vk_command_buffer = VK_NULL_HANDLE;
}

static void vkd3d_buffer_destroy(struct vkd3d_buffer *buffer, struct d3d12_device *device)
{
    d3d12_device_retire_gpu_backing(device, VK_NULL_HANDLE, buffer->vk_buffer, buffer->vk_memory, false);
}

static void d3d12_command_allocator_reset_descriptor_pool_array(struct d3d12_command_allocator *allocator,
        enum vkd3d_shader_descriptor_type type)
{
    struct vkd3d_vk_descriptor_pool_array *array = &allocator->descriptor_pools[type];
    struct d3d12_device *device = allocator->device;
    const struct vkd3d_vk_device_procs *vk_procs;
    const struct vkd3d_vk_descriptor_pool *pool;
    size_t i;

    vk_procs = &device->vk_procs;
    for (i = 0; i < array->count; ++i)
    {
        pool = &array->pools[i];
        if (pool->descriptor_count < allocator->vk_pool_sizes[type]
                || !vkd3d_vk_descriptor_pool_array_push_array(&allocator->free_descriptor_pools[type], pool, 1))
            VK_CALL(vkDestroyDescriptorPool(device->vk_device, pool->vk_pool, NULL));
        else
            VK_CALL(vkResetDescriptorPool(device->vk_device, pool->vk_pool, 0));
    }
    array->count = 0;
}

static void d3d12_command_allocator_free_resources(struct d3d12_command_allocator *allocator,
        bool keep_reusable_resources)
{
    struct d3d12_device *device = allocator->device;
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    unsigned int i;

    memset(allocator->vk_descriptor_pools, 0, sizeof(allocator->vk_descriptor_pools));
    vkd3d_vk_descriptor_pool_array_destroy_pools(&allocator->mesh_batch_pools, device);
    allocator->mesh_batch_pool = VK_NULL_HANDLE;

    if (keep_reusable_resources)
    {
        for (i = 0; i < ARRAY_SIZE(allocator->descriptor_pools); ++i)
        {
            d3d12_command_allocator_reset_descriptor_pool_array(allocator, i);
        }
    }
    else
    {
        for (i = 0; i < ARRAY_SIZE(allocator->free_descriptor_pools); ++i)
        {
            vkd3d_vk_descriptor_pool_array_destroy_pools(&allocator->free_descriptor_pools[i], device);
        }
    }

    /* The GPU is done with a reset allocator's lists: its transfer buffers can serve other lists. */
    vkd3d_mutex_lock(&device->transfer_pool_mutex);
    for (i = 0; i < allocator->transfer_buffer_count; ++i)
    {
        struct vkd3d_buffer *buffer = &allocator->transfer_buffers[i];

        if (buffer->size && device->transfer_pool_bytes + buffer->size <= VKD3D_TRANSFER_POOL_MAX_BYTES
                && vkd3d_array_reserve((void **)&device->transfer_pool, &device->transfer_pool_size,
                device->transfer_pool_count + 1, sizeof(*device->transfer_pool)))
        {
            device->transfer_pool[device->transfer_pool_count++] = *buffer;
            device->transfer_pool_bytes += buffer->size;
        }
        else
        {
            vkd3d_buffer_destroy(buffer, device);
        }
    }
    vkd3d_mutex_unlock(&device->transfer_pool_mutex);
    allocator->transfer_buffer_count = 0;

    while (allocator->indirect_copy_resource_count)
        vkd3d_resource_decref(allocator->indirect_copy_resources[--allocator->indirect_copy_resource_count]);
    memset(allocator->mesh_batch_address_resources, 0, sizeof(allocator->mesh_batch_address_resources));

    for (i = 0; i < allocator->buffer_view_count; ++i)
    {
        VK_CALL(vkDestroyBufferView(device->vk_device, allocator->buffer_views[i], NULL));
    }
    allocator->buffer_view_count = 0;
    memset(allocator->root_buffer_views, 0, sizeof(allocator->root_buffer_views));

    for (i = 0; i < allocator->view_count; ++i)
    {
        vkd3d_view_decref(allocator->views[i], device);
    }
    allocator->view_count = 0;

    for (i = 0; i < allocator->cubin_count; ++i)
    {
        vkd3d_cubin_decref(allocator->cubins[i]);
    }
    allocator->cubin_count = 0;

    for (i = 0; i < ARRAY_SIZE(allocator->descriptor_pools); ++i)
    {
        vkd3d_vk_descriptor_pool_array_destroy_pools(&allocator->descriptor_pools[i], device);
    }

    while (allocator->static_sampler_signature_count)
        d3d12_root_signature_decref(allocator->static_sampler_signatures[--allocator->static_sampler_signature_count]);

    for (i = 0; i < allocator->framebuffer_count; ++i)
    {
        VK_CALL(vkDestroyFramebuffer(device->vk_device, allocator->framebuffers[i], NULL));
    }
    allocator->framebuffer_count = 0;
    memset(allocator->fb_cache, 0, sizeof(allocator->fb_cache));

    for (i = 0; i < allocator->raw_image_view_count; ++i)
    {
        VK_CALL(vkDestroyImageView(device->vk_device, allocator->raw_image_views[i], NULL));
    }
    allocator->raw_image_view_count = 0;

    for (i = 0; i < allocator->pass_count; ++i)
    {
        VK_CALL(vkDestroyRenderPass(device->vk_device, allocator->passes[i], NULL));
    }
    allocator->pass_count = 0;
}

/* ID3D12CommandAllocator */
static inline struct d3d12_command_allocator *impl_from_ID3D12CommandAllocator(ID3D12CommandAllocator *iface)
{
    return CONTAINING_RECORD(iface, struct d3d12_command_allocator, ID3D12CommandAllocator_iface);
}

static HRESULT STDMETHODCALLTYPE d3d12_command_allocator_QueryInterface(ID3D12CommandAllocator *iface,
        REFIID riid, void **object)
{
    TRACE("iface %p, riid %s, object %p.\n", iface, debugstr_guid(riid), object);

    if (IsEqualGUID(riid, &IID_ID3D12CommandAllocator)
            || IsEqualGUID(riid, &IID_ID3D12Pageable)
            || IsEqualGUID(riid, &IID_ID3D12DeviceChild)
            || IsEqualGUID(riid, &IID_ID3D12Object)
            || IsEqualGUID(riid, &IID_IUnknown))
    {
        ID3D12CommandAllocator_AddRef(iface);
        *object = iface;
        return S_OK;
    }

    WARN("%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid(riid));

    *object = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE d3d12_command_allocator_AddRef(ID3D12CommandAllocator *iface)
{
    struct d3d12_command_allocator *allocator = impl_from_ID3D12CommandAllocator(iface);
    unsigned int refcount = vkd3d_atomic_increment_u32(&allocator->refcount);

    TRACE("%p increasing refcount to %u.\n", allocator, refcount);

    return refcount;
}

static ULONG STDMETHODCALLTYPE d3d12_command_allocator_Release(ID3D12CommandAllocator *iface)
{
    struct d3d12_command_allocator *allocator = impl_from_ID3D12CommandAllocator(iface);
    unsigned int refcount = vkd3d_atomic_decrement_u32(&allocator->refcount);
    size_t i;

    TRACE("%p decreasing refcount to %u.\n", allocator, refcount);

    if (!refcount)
    {
        struct d3d12_device *device = allocator->device;
        const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;

        vkd3d_private_store_destroy(&allocator->private_store);

        vkd3d_mutex_lock(&allocator->mutex);
        if (allocator->current_command_list)
            d3d12_command_list_allocator_destroyed(allocator->current_command_list);
        vkd3d_mutex_unlock(&allocator->mutex);

        vkd3d_atomic_increment_u64(&allocator->state->generation);
        d3d12_command_allocator_state_release(allocator->state);
        d3d12_command_allocator_free_resources(allocator, false);
        vkd3d_vk_descriptor_pool_array_cleanup(&allocator->mesh_batch_pools);
        vkd3d_free(allocator->static_sampler_signatures);
        vkd3d_free(allocator->transfer_buffers);
        vkd3d_free(allocator->indirect_copy_resources);
        vkd3d_free(allocator->buffer_views);
        vkd3d_free(allocator->raw_image_views);
        vkd3d_free(allocator->views);
        vkd3d_free(allocator->cubins);
        for (i = 0; i < ARRAY_SIZE(allocator->free_descriptor_pools); ++i)
        {
            vkd3d_vk_descriptor_pool_array_cleanup(&allocator->descriptor_pools[i]);
            vkd3d_vk_descriptor_pool_array_cleanup(&allocator->free_descriptor_pools[i]);
        }
        vkd3d_free(allocator->framebuffers);
        vkd3d_free(allocator->passes);

        /* All command buffers are implicitly freed when a pool is destroyed. */
        vkd3d_free(allocator->command_buffers);
        VK_CALL(vkDestroyCommandPool(device->vk_device, allocator->vk_command_pool, NULL));
        vkd3d_mutex_destroy(&allocator->mutex);

        vkd3d_free(allocator);

        d3d12_device_release(device);
    }

    return refcount;
}

static HRESULT STDMETHODCALLTYPE d3d12_command_allocator_GetPrivateData(ID3D12CommandAllocator *iface,
        REFGUID guid, UINT *data_size, void *data)
{
    struct d3d12_command_allocator *allocator = impl_from_ID3D12CommandAllocator(iface);

    TRACE("iface %p, guid %s, data_size %p, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return vkd3d_get_private_data(&allocator->private_store, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_command_allocator_SetPrivateData(ID3D12CommandAllocator *iface,
        REFGUID guid, UINT data_size, const void *data)
{
    struct d3d12_command_allocator *allocator = impl_from_ID3D12CommandAllocator(iface);

    TRACE("iface %p, guid %s, data_size %u, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return vkd3d_set_private_data(&allocator->private_store, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_command_allocator_SetPrivateDataInterface(ID3D12CommandAllocator *iface,
        REFGUID guid, const IUnknown *data)
{
    struct d3d12_command_allocator *allocator = impl_from_ID3D12CommandAllocator(iface);

    TRACE("iface %p, guid %s, data %p.\n", iface, debugstr_guid(guid), data);

    return vkd3d_set_private_data_interface(&allocator->private_store, guid, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_command_allocator_SetName(ID3D12CommandAllocator *iface, const WCHAR *name)
{
    struct d3d12_command_allocator *allocator = impl_from_ID3D12CommandAllocator(iface);

    TRACE("iface %p, name %s.\n", iface, debugstr_w(name, allocator->device->wchar_size));

    return vkd3d_set_vk_object_name(allocator->device, (uint64_t)allocator->vk_command_pool,
            VK_DEBUG_REPORT_OBJECT_TYPE_COMMAND_POOL_EXT, name);
}

static HRESULT STDMETHODCALLTYPE d3d12_command_allocator_GetDevice(ID3D12CommandAllocator *iface, REFIID iid, void **device)
{
    struct d3d12_command_allocator *allocator = impl_from_ID3D12CommandAllocator(iface);

    TRACE("iface %p, iid %s, device %p.\n", iface, debugstr_guid(iid), device);

    return d3d12_device_query_interface(allocator->device, iid, device);
}

static HRESULT STDMETHODCALLTYPE d3d12_command_allocator_Reset(ID3D12CommandAllocator *iface)
{
    enum { MAX_RETAINED_COMMAND_BUFFERS = 64 };
    struct d3d12_command_allocator *allocator = impl_from_ID3D12CommandAllocator(iface);
    const struct vkd3d_vk_device_procs *vk_procs;
    struct d3d12_command_list *list;
    struct d3d12_device *device;
    VkResult vr;

    TRACE("iface %p.\n", iface);

    vkd3d_mutex_lock(&allocator->mutex);

    if ((list = allocator->current_command_list))
    {
        if (list->is_recording)
        {
            vkd3d_mutex_unlock(&allocator->mutex);
            WARN("A command list using this allocator is in the recording state.\n");
            return E_FAIL;
        }

        TRACE("Resetting command list %p.\n", list);
    }

    device = allocator->device;
    vk_procs = &device->vk_procs;

    /* The intent here is to recycle memory, so do not use RELEASE_RESOURCES_BIT here. */
    if ((vr = VK_CALL(vkResetCommandPool(device->vk_device, allocator->vk_command_pool, 0))))
    {
        vkd3d_mutex_unlock(&allocator->mutex);
        WARN("Resetting command pool failed, vr %d.\n", vr);
        return hresult_from_vk_result(vr);
    }

    vkd3d_atomic_increment_u64(&allocator->state->generation);
    allocator->recorded_command_buffer_count = 0;
    if (allocator->command_buffer_count > MAX_RETAINED_COMMAND_BUFFERS)
    {
        VK_CALL(vkFreeCommandBuffers(device->vk_device, allocator->vk_command_pool,
                allocator->command_buffer_count - MAX_RETAINED_COMMAND_BUFFERS,
                allocator->command_buffers + MAX_RETAINED_COMMAND_BUFFERS));
        allocator->command_buffer_count = MAX_RETAINED_COMMAND_BUFFERS;
    }
    d3d12_command_allocator_free_resources(allocator, true);

    vkd3d_mutex_unlock(&allocator->mutex);
    return S_OK;
}

static const struct ID3D12CommandAllocatorVtbl d3d12_command_allocator_vtbl =
{
    /* IUnknown methods */
    d3d12_command_allocator_QueryInterface,
    d3d12_command_allocator_AddRef,
    d3d12_command_allocator_Release,
    /* ID3D12Object methods */
    d3d12_command_allocator_GetPrivateData,
    d3d12_command_allocator_SetPrivateData,
    d3d12_command_allocator_SetPrivateDataInterface,
    d3d12_command_allocator_SetName,
    /* ID3D12DeviceChild methods */
    d3d12_command_allocator_GetDevice,
    /* ID3D12CommandAllocator methods */
    d3d12_command_allocator_Reset,
};

static struct d3d12_command_allocator *unsafe_impl_from_ID3D12CommandAllocator(ID3D12CommandAllocator *iface)
{
    if (!iface)
        return NULL;
    VKD3D_ASSERT(iface->lpVtbl == &d3d12_command_allocator_vtbl);
    return impl_from_ID3D12CommandAllocator(iface);
}

struct vkd3d_queue *d3d12_device_get_vkd3d_queue(struct d3d12_device *device,
        D3D12_COMMAND_LIST_TYPE type)
{
    switch (type)
    {
        case D3D12_COMMAND_LIST_TYPE_DIRECT:
            return device->direct_queue;
        case D3D12_COMMAND_LIST_TYPE_COMPUTE:
            return device->compute_queue;
        case D3D12_COMMAND_LIST_TYPE_COPY:
            return device->copy_queue;
        default:
            FIXME("Unhandled command list type %#x.\n", type);
            return NULL;
    }
}

static HRESULT d3d12_command_allocator_init(struct d3d12_command_allocator *allocator,
        struct d3d12_device *device, D3D12_COMMAND_LIST_TYPE type)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkCommandPoolCreateInfo command_pool_info;
    struct vkd3d_queue *queue;
    VkResult vr;
    HRESULT hr;
    size_t i;

    if (FAILED(hr = vkd3d_private_store_init(&allocator->private_store)))
        return hr;

    if (!(allocator->state = vkd3d_calloc(1, sizeof(*allocator->state))))
    {
        vkd3d_private_store_destroy(&allocator->private_store);
        return E_OUTOFMEMORY;
    }
    allocator->state->refcount = 1;

    if (!(queue = d3d12_device_get_vkd3d_queue(device, type)))
        queue = device->direct_queue;

    allocator->ID3D12CommandAllocator_iface.lpVtbl = &d3d12_command_allocator_vtbl;
    allocator->refcount = 1;

    allocator->type = type;
    allocator->vk_queue_flags = queue->vk_queue_flags;
    vkd3d_mutex_init(&allocator->mutex);

    command_pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    command_pool_info.pNext = NULL;
    /* Do not use RESET_COMMAND_BUFFER_BIT. This allows the CommandPool to be a D3D12-style command pool.
     * Memory is owned by the pool and CommandBuffers become lightweight handles,
     * assuming a half-decent driver implementation. */
    command_pool_info.flags = 0;
    command_pool_info.queueFamilyIndex = queue->vk_family_index;

    if ((vr = VK_CALL(vkCreateCommandPool(device->vk_device, &command_pool_info, NULL,
            &allocator->vk_command_pool))) < 0)
    {
        WARN("Failed to create Vulkan command pool, vr %d.\n", vr);
        vkd3d_mutex_destroy(&allocator->mutex);
        d3d12_command_allocator_state_release(allocator->state);
        vkd3d_private_store_destroy(&allocator->private_store);
        return hresult_from_vk_result(vr);
    }

    memset(allocator->vk_descriptor_pools, 0, sizeof(allocator->vk_descriptor_pools));
    allocator->mesh_batch_pool = VK_NULL_HANDLE;
    vkd3d_vk_descriptor_pool_array_init(&allocator->mesh_batch_pools);
    allocator->static_sampler_signatures = NULL;
    allocator->static_sampler_signatures_size = 0;
    allocator->static_sampler_signature_count = 0;

    for (i = 0; i < ARRAY_SIZE(allocator->free_descriptor_pools); ++i)
    {
        vkd3d_vk_descriptor_pool_array_init(&allocator->free_descriptor_pools[i]);
    }

    allocator->passes = NULL;
    allocator->passes_size = 0;
    allocator->pass_count = 0;

    allocator->framebuffers = NULL;
    allocator->framebuffers_size = 0;
    allocator->framebuffer_count = 0;
    memset(allocator->fb_cache, 0, sizeof(allocator->fb_cache));

    for (i = 0; i < ARRAY_SIZE(allocator->descriptor_pools); ++i)
    {
        vkd3d_vk_descriptor_pool_array_init(&allocator->descriptor_pools[i]);
        allocator->vk_pool_sizes[i] = min(VKD3D_INITIAL_DESCRIPTORS_POOL_SIZE, device->vk_pool_limits[i]);
    }

    allocator->views = NULL;
    allocator->views_size = 0;
    allocator->view_count = 0;

    allocator->cubins = NULL;
    allocator->cubins_size = 0;
    allocator->cubin_count = 0;

    allocator->buffer_views = NULL;
    allocator->buffer_views_size = 0;
    allocator->buffer_view_count = 0;
    memset(allocator->root_buffer_views, 0, sizeof(allocator->root_buffer_views));

    allocator->raw_image_views = NULL;
    allocator->raw_image_views_size = 0;
    allocator->raw_image_view_count = 0;

    allocator->transfer_buffers = NULL;
    allocator->transfer_buffers_size = 0;
    allocator->transfer_buffer_count = 0;
    allocator->indirect_copy_resources = NULL;
    allocator->indirect_copy_resources_size = 0;
    allocator->indirect_copy_resource_count = 0;
    memset(allocator->mesh_batch_address_resources, 0, sizeof(allocator->mesh_batch_address_resources));

    allocator->command_buffers = NULL;
    allocator->command_buffers_size = 0;
    allocator->command_buffer_count = 0;
    allocator->recorded_command_buffer_count = 0;

    allocator->current_command_list = NULL;

    d3d12_device_add_ref(allocator->device = device);

    return S_OK;
}

HRESULT d3d12_command_allocator_create(struct d3d12_device *device,
        D3D12_COMMAND_LIST_TYPE type, struct d3d12_command_allocator **allocator)
{
    struct d3d12_command_allocator *object;
    HRESULT hr;

    if (!(D3D12_COMMAND_LIST_TYPE_DIRECT <= type && type <= D3D12_COMMAND_LIST_TYPE_COPY))
    {
        WARN("Invalid type %#x.\n", type);
        return E_INVALIDARG;
    }

    if (!(object = vkd3d_malloc(sizeof(*object))))
        return E_OUTOFMEMORY;

    if (FAILED(hr = d3d12_command_allocator_init(object, device, type)))
    {
        vkd3d_free(object);
        return hr;
    }

    TRACE("Created command allocator %p.\n", object);

    *allocator = object;

    return S_OK;
}

static void d3d12_command_signature_incref(struct d3d12_command_signature *signature)
{
    vkd3d_atomic_increment_u32(&signature->internal_refcount);
}

static void d3d12_command_signature_decref(struct d3d12_command_signature *signature)
{
    unsigned int refcount = vkd3d_atomic_decrement_u32(&signature->internal_refcount);

    if (!refcount)
    {
        struct d3d12_device *device = signature->device;

        vkd3d_private_store_destroy(&signature->private_store);

        vkd3d_free((void *)signature->desc.pArgumentDescs);
        vkd3d_free(signature);

        d3d12_device_release(device);
    }
}

/* ID3D12CommandList */
static inline struct d3d12_command_list *impl_from_ID3D12GraphicsCommandList6(ID3D12GraphicsCommandList6 *iface)
{
    return CONTAINING_RECORD(iface, struct d3d12_command_list, ID3D12GraphicsCommandList6_iface);
}

static void d3d12_command_list_invalidate_current_framebuffer(struct d3d12_command_list *list)
{
    list->current_framebuffer = VK_NULL_HANDLE;
}

static inline void d3d12_command_list_bind_pipeline(struct d3d12_command_list *list,
        enum vkd3d_pipeline_bind_point bind_point, VkPipeline pipeline)
{
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;

    if (list->bound_pipelines[bind_point] == pipeline)
        return;

    TRACE("Binding Vulkan pipeline %#"PRIx64" at bind point %u on list %p.\n", (uint64_t)pipeline, bind_point, list);
    VK_CALL(vkCmdBindPipeline(list->vk_command_buffer, list->pipeline_bindings[bind_point].vk_bind_point, pipeline));
    list->bound_pipelines[bind_point] = pipeline;
}

static void d3d12_command_list_end_current_render_pass(struct d3d12_command_list *list)
{
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;

    if (list->xfb_enabled)
    {
        VK_CALL(vkCmdEndTransformFeedbackEXT(list->vk_command_buffer, 0, ARRAY_SIZE(list->so_counter_buffers),
                list->so_counter_buffers, list->so_counter_buffer_offsets));
    }

    if (list->current_render_pass)
        VK_CALL(vkCmdEndRenderPass(list->vk_command_buffer));

    list->current_render_pass = VK_NULL_HANDLE;

    if (list->xfb_enabled)
    {
        VkMemoryBarrier vk_barrier;

        /* We need a barrier between pause and resume. */
        vk_barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        vk_barrier.pNext = NULL;
        vk_barrier.srcAccessMask = VK_ACCESS_TRANSFORM_FEEDBACK_COUNTER_WRITE_BIT_EXT;
        vk_barrier.dstAccessMask = VK_ACCESS_TRANSFORM_FEEDBACK_COUNTER_READ_BIT_EXT;
        VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer,
                VK_PIPELINE_STAGE_TRANSFORM_FEEDBACK_BIT_EXT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, 0,
                1, &vk_barrier, 0, NULL, 0, NULL));

        list->xfb_enabled = false;
    }
}

static void d3d12_command_list_invalidate_current_render_pass(struct d3d12_command_list *list)
{
    d3d12_command_list_end_current_render_pass(list);
}

static void d3d12_command_list_invalidate_bindings(struct d3d12_command_list *list,
        struct d3d12_pipeline_state *state)
{
    if (state && state->uav_counters.binding_count)
    {
        enum vkd3d_pipeline_bind_point bind_point = (enum vkd3d_pipeline_bind_point)state->vk_bind_point;
        struct vkd3d_pipeline_bindings *bindings = &list->pipeline_bindings[bind_point];

        vkd3d_array_reserve((void **)&bindings->vk_uav_counter_views, &bindings->vk_uav_counter_views_size,
                state->uav_counters.binding_count, sizeof(*bindings->vk_uav_counter_views));
        memset(bindings->vk_uav_counter_views, 0,
                state->uav_counters.binding_count * sizeof(*bindings->vk_uav_counter_views));
        bindings->uav_counters_dirty = true;
    }
}

static void d3d12_command_list_invalidate_root_parameters(struct d3d12_command_list *list,
        enum vkd3d_pipeline_bind_point bind_point)
{
    struct vkd3d_pipeline_bindings *bindings = &list->pipeline_bindings[bind_point];

    if (!bindings->root_signature)
        return;

    bindings->descriptor_set_count = 0;
    bindings->descriptor_table_dirty_mask = bindings->descriptor_table_active_mask & bindings->root_signature->descriptor_table_mask;
    bindings->push_descriptor_dirty_mask = bindings->push_descriptor_active_mask & bindings->root_signature->push_descriptor_mask;
    bindings->cbv_srv_uav_heap_id = 0;
    bindings->sampler_heap_id = 0;
}

static bool vk_barrier_parameters_from_d3d12_resource_state(unsigned int state, unsigned int stencil_state,
        const struct d3d12_resource *resource, VkQueueFlags vk_queue_flags, const struct vkd3d_vulkan_info *vk_info,
        VkAccessFlags *access_mask, VkPipelineStageFlags *stage_flags, VkImageLayout *image_layout,
        struct d3d12_device *device)
{
    bool is_swapchain_image = resource && (resource->flags & VKD3D_RESOURCE_PRESENT_STATE_TRANSITION);
    VkPipelineStageFlags queue_shader_stages = 0;

    if (vk_queue_flags & VK_QUEUE_GRAPHICS_BIT)
    {
        queue_shader_stages |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT
                | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        if (device->vk_info.geometry_shaders)
            queue_shader_stages |= VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT;
        if (device->vk_info.tessellation_shaders)
            queue_shader_stages |= VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT
                    | VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT;
        /* Mesh/task shaders read and write descriptors like any other shader stage;
         * without these bits barriers do not order mesh shader accesses at all. */
        if (device->vk_info.EXT_mesh_shader)
            queue_shader_stages |= VK_PIPELINE_STAGE_TASK_SHADER_BIT_EXT
                    | VK_PIPELINE_STAGE_MESH_SHADER_BIT_EXT;
    }
    if (vk_queue_flags & VK_QUEUE_COMPUTE_BIT)
        queue_shader_stages |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;

    switch (state)
    {
        case D3D12_RESOURCE_STATE_COMMON: /* D3D12_RESOURCE_STATE_PRESENT */
            /* The COMMON state is used for ownership transfer between
             * DIRECT/COMPUTE and COPY queues. Additionally, a texture has to
             * be in the COMMON state to be accessed by CPU. Moreover,
             * resources can be implicitly promoted to other states out of the
             * COMMON state, and the resource state can decay to the COMMON
             * state when GPU finishes execution of a command list. */
            if (is_swapchain_image)
            {
                if (resource->present_state != D3D12_RESOURCE_STATE_PRESENT)
                    return vk_barrier_parameters_from_d3d12_resource_state(resource->present_state, 0,
                            resource, vk_queue_flags, vk_info, access_mask, stage_flags, image_layout, device);

                *access_mask = VK_ACCESS_MEMORY_READ_BIT;
                *stage_flags = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                if (image_layout)
                    *image_layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
                return true;
            }

            *access_mask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT;
            *stage_flags = VK_PIPELINE_STAGE_HOST_BIT;
            if (image_layout)
                *image_layout = VK_IMAGE_LAYOUT_GENERAL;
            return true;

        /* Handle write states. */
        case D3D12_RESOURCE_STATE_RENDER_TARGET:
            *access_mask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
                    | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            *stage_flags = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            if (image_layout)
                *image_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            return true;

        case D3D12_RESOURCE_STATE_UNORDERED_ACCESS:
            *access_mask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            *stage_flags = queue_shader_stages;
            if (image_layout)
                *image_layout = VK_IMAGE_LAYOUT_GENERAL;
            return true;

        case D3D12_RESOURCE_STATE_DEPTH_WRITE:
            *access_mask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT
                    | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            *stage_flags = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
                    | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
            if (image_layout)
            {
                if (!stencil_state || (stencil_state & D3D12_RESOURCE_STATE_DEPTH_WRITE))
                    *image_layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                else
                    *image_layout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL_KHR;
            }
            return true;

        case D3D12_RESOURCE_STATE_COPY_DEST:
        case D3D12_RESOURCE_STATE_RESOLVE_DEST:
            *access_mask = VK_ACCESS_TRANSFER_WRITE_BIT;
            *stage_flags = VK_PIPELINE_STAGE_TRANSFER_BIT;
            if (image_layout)
                *image_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            return true;

        case D3D12_RESOURCE_STATE_STREAM_OUT:
            *access_mask = VK_ACCESS_TRANSFORM_FEEDBACK_WRITE_BIT_EXT
                    | VK_ACCESS_TRANSFORM_FEEDBACK_COUNTER_READ_BIT_EXT
                    | VK_ACCESS_TRANSFORM_FEEDBACK_COUNTER_WRITE_BIT_EXT;
            *stage_flags = VK_PIPELINE_STAGE_TRANSFORM_FEEDBACK_BIT_EXT
                    | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
            if (image_layout)
                *image_layout = VK_IMAGE_LAYOUT_UNDEFINED;
            return true;

        /* Set the Vulkan image layout for read-only states. */
        case D3D12_RESOURCE_STATE_DEPTH_READ:
        case D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE:
        case D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE:
        case D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
                | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE:
            *access_mask = 0;
            *stage_flags = 0;
            if (image_layout)
            {
                if (stencil_state & D3D12_RESOURCE_STATE_DEPTH_WRITE)
                {
                    *image_layout = VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL_KHR;
                    *access_mask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                }
                else
                {
                    *image_layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
                }
            }
            break;

        case D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE:
        case D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE:
        case D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE:
            *access_mask = 0;
            *stage_flags = 0;
            if (image_layout)
                *image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            break;

        case D3D12_RESOURCE_STATE_COPY_SOURCE:
        case D3D12_RESOURCE_STATE_RESOLVE_SOURCE:
            *access_mask = 0;
            *stage_flags = 0;
            if (image_layout)
                *image_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            break;

        default:
            *access_mask = 0;
            *stage_flags = 0;
            if (image_layout)
                *image_layout = VK_IMAGE_LAYOUT_GENERAL;
            break;
    }

    /* Handle read-only states. */
    VKD3D_ASSERT(!is_write_resource_state(state));

    if (state & D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER)
    {
        *access_mask |= VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT
                | VK_ACCESS_UNIFORM_READ_BIT;
        *stage_flags |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT
                | queue_shader_stages;
        state &= ~D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
    }

    if (state & D3D12_RESOURCE_STATE_INDEX_BUFFER)
    {
        *access_mask |= VK_ACCESS_INDEX_READ_BIT;
        *stage_flags |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
        state &= ~D3D12_RESOURCE_STATE_INDEX_BUFFER;
    }

    if (state & D3D12_RESOURCE_STATE_DEPTH_READ)
    {
        *access_mask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        *stage_flags |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
                | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        state &= ~D3D12_RESOURCE_STATE_DEPTH_READ;
    }

    if (state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
    {
        *access_mask |= VK_ACCESS_SHADER_READ_BIT;
        *stage_flags |= (queue_shader_stages & ~VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        state &= ~D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }
    if (state & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
    {
        *access_mask |= VK_ACCESS_SHADER_READ_BIT;
        *stage_flags |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        state &= ~D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    }

    if (state & D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT) /* D3D12_RESOURCE_STATE_PREDICATION */
    {
        *access_mask |= VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
        *stage_flags |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
        if (vk_queue_flags & VK_QUEUE_COMPUTE_BIT)
            *stage_flags |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        if (vk_info->EXT_conditional_rendering)
        {
            *access_mask |= VK_ACCESS_CONDITIONAL_RENDERING_READ_BIT_EXT;
            *stage_flags |= VK_PIPELINE_STAGE_CONDITIONAL_RENDERING_BIT_EXT;
        }
        state &= ~D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    }

    if (state & (D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_RESOLVE_SOURCE))
    {
        *access_mask |= VK_ACCESS_TRANSFER_READ_BIT;
        *stage_flags |= VK_PIPELINE_STAGE_TRANSFER_BIT;
        state &= ~(D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    }

    if (state)
    {
        WARN("Invalid resource state %#x.\n", state);
        return false;
    }
    return true;
}

static void d3d12_command_list_transition_resource_to_initial_state(struct d3d12_command_list *list,
        struct d3d12_resource *resource)
{
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    const struct vkd3d_vulkan_info *vk_info = &list->device->vk_info;
    VkPipelineStageFlags src_stage_mask, dst_stage_mask;
    VkImageMemoryBarrier barrier;

    VKD3D_ASSERT(d3d12_resource_is_texture(resource));

    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.pNext = NULL;

    /* vkQueueSubmit() defines a memory dependency with prior host writes. */
    src_stage_mask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    barrier.srcAccessMask = 0;
    barrier.oldLayout = d3d12_resource_is_cpu_accessible(resource) ?
            VK_IMAGE_LAYOUT_PREINITIALIZED : VK_IMAGE_LAYOUT_UNDEFINED;

    if (!vk_barrier_parameters_from_d3d12_resource_state(resource->initial_state, 0,
            resource, list->vk_queue_flags, vk_info, &barrier.dstAccessMask,
            &dst_stage_mask, &barrier.newLayout, list->device))
    {
        FIXME("Unhandled state %#x.\n", resource->initial_state);
        return;
    }

    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = resource->u.vk_image;
    barrier.subresourceRange.aspectMask = resource->format->vk_aspect_mask;
    barrier.subresourceRange.baseMipLevel = 0;
    barrier.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;

    TRACE("Initial state %#x transition for resource %p (old layout %#x, new layout %#x).\n",
            resource->initial_state, resource, barrier.oldLayout, barrier.newLayout);

    VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, src_stage_mask, dst_stage_mask, 0,
            0, NULL, 0, NULL, 1, &barrier));
}

static void d3d12_command_list_track_resource_usage(struct d3d12_command_list *list,
        struct d3d12_resource *resource)
{
    if (resource->flags & VKD3D_RESOURCE_INITIAL_STATE_TRANSITION)
    {
        d3d12_command_list_end_current_render_pass(list);

        d3d12_command_list_transition_resource_to_initial_state(list, resource);
        resource->flags &= ~VKD3D_RESOURCE_INITIAL_STATE_TRANSITION;
    }
}

static const GUID IID_ID3D12GraphicsCommandListExt_vkd3d  = {0x77a86b09, 0x2bea, 0x4801, {0xb8, 0x9a, 0x37, 0x64, 0x8e, 0x10, 0x4a, 0xf1}};
static const GUID IID_ID3D12GraphicsCommandListExt1_vkd3d = {0xd53b0028, 0xafb4, 0x4b65, {0xa4, 0xf1, 0x7b, 0x0d, 0xaa, 0xa6, 0x5b, 0x4f}};

static inline struct d3d12_command_list *impl_from_ID3D12GraphicsCommandListExt1(
        vkd3d_d3d12_command_list_ext *iface)
{
    return CONTAINING_RECORD(iface, struct d3d12_command_list, ID3D12GraphicsCommandListExt1_iface);
}

static HRESULT STDMETHODCALLTYPE d3d12_command_list_ext_QueryInterface(
        vkd3d_d3d12_command_list_ext *iface, REFIID iid, void **object)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandListExt1(iface);
    return ID3D12GraphicsCommandList6_QueryInterface(&list->ID3D12GraphicsCommandList6_iface, iid, object);
}

static ULONG STDMETHODCALLTYPE d3d12_command_list_ext_AddRef(vkd3d_d3d12_command_list_ext *iface)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandListExt1(iface);
    return ID3D12GraphicsCommandList6_AddRef(&list->ID3D12GraphicsCommandList6_iface);
}

static ULONG STDMETHODCALLTYPE d3d12_command_list_ext_Release(vkd3d_d3d12_command_list_ext *iface)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandListExt1(iface);
    return ID3D12GraphicsCommandList6_Release(&list->ID3D12GraphicsCommandList6_iface);
}

static HRESULT STDMETHODCALLTYPE d3d12_command_list_ext_GetVulkanHandle(
        vkd3d_d3d12_command_list_ext *iface, VkCommandBuffer *vk_cmd)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandListExt1(iface);
    if (!vk_cmd)
        return E_INVALIDARG;
    *vk_cmd = list->vk_command_buffer;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE d3d12_command_list_ext_LaunchCubinShaderEx(
        vkd3d_d3d12_command_list_ext *iface, struct vkd3d_cubin_data_handle *handle,
        UINT32 grid_x, UINT32 grid_y, UINT32 grid_z, UINT32 smem_size,
        const void *params, UINT32 param_size, const void *raw_params, UINT32 raw_params_count)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandListExt1(iface);
    struct d3d12_device *device = list->device;
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkCuLaunchInfoNVX launch_info;
    size_t param_size_val;
    const void *extras[5];

    if (!handle || !handle->vkCuFunction || !list->is_recording)
        return E_INVALIDARG;
    if (!device->vk_info.NVX_binary_import || !vk_procs->vkCmdCuLaunchKernelNVX)
        return E_NOTIMPL;

    d3d12_command_list_end_current_render_pass(list);

    if (device->cuda_interop_mode == VKD3D_CUDA_INTEROP_PROBE)
        return S_OK;

    if (list->allocator && vkd3d_array_reserve((void **)&list->allocator->cubins, &list->allocator->cubins_size,
            list->allocator->cubin_count + 1, sizeof(*list->allocator->cubins)))
    {
        vkd3d_atomic_increment_u32(&handle->refcount);
        list->allocator->cubins[list->allocator->cubin_count++] = handle;
    }

    memset(&launch_info, 0, sizeof(launch_info));
    launch_info.sType = VK_STRUCTURE_TYPE_CU_LAUNCH_INFO_NVX;
    launch_info.function = handle->vkCuFunction;
    launch_info.gridDimX = grid_x;
    launch_info.gridDimY = grid_y;
    launch_info.gridDimZ = grid_z;
    launch_info.blockDimX = handle->blockX;
    launch_info.blockDimY = handle->blockY;
    launch_info.blockDimZ = handle->blockZ;
    launch_info.sharedMemBytes = smem_size;

    if (raw_params && raw_params_count)
    {
        launch_info.paramCount = raw_params_count;
        launch_info.pParams = (const void * const *)raw_params;
    }
    if (params && param_size)
    {
        param_size_val = param_size;
        extras[0] = (const void *)(uintptr_t)0x01; /* CU_LAUNCH_PARAM_BUFFER_POINTER */
        extras[1] = params;
        extras[2] = (const void *)(uintptr_t)0x02; /* CU_LAUNCH_PARAM_BUFFER_SIZE */
        extras[3] = &param_size_val;
        extras[4] = (const void *)(uintptr_t)0x00; /* CU_LAUNCH_PARAM_END */
        launch_info.extraCount = 5;
        launch_info.pExtras = extras;
    }

    VK_CALL(vkCmdCuLaunchKernelNVX(list->vk_command_buffer, &launch_info));
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE d3d12_command_list_ext_LaunchCubinShader(
        vkd3d_d3d12_command_list_ext *iface, struct vkd3d_cubin_data_handle *handle,
        UINT32 grid_x, UINT32 grid_y, UINT32 grid_z, const void *params, UINT32 param_size)
{
    return d3d12_command_list_ext_LaunchCubinShaderEx(iface, handle, grid_x, grid_y, grid_z,
            0, params, param_size, NULL, 0);
}

static const vkd3d_d3d12_command_list_ext_vtbl d3d12_command_list_ext_vtbl =
{
    d3d12_command_list_ext_QueryInterface,
    d3d12_command_list_ext_AddRef,
    d3d12_command_list_ext_Release,
    d3d12_command_list_ext_GetVulkanHandle,
    d3d12_command_list_ext_LaunchCubinShader,
    d3d12_command_list_ext_LaunchCubinShaderEx,
};

static HRESULT STDMETHODCALLTYPE d3d12_command_list_QueryInterface(ID3D12GraphicsCommandList6 *iface,
        REFIID iid, void **object)
{
    TRACE("iface %p, iid %s, object %p.\n", iface, debugstr_guid(iid), object);

    if (IsEqualGUID(iid, &IID_ID3D12GraphicsCommandList6)
            || IsEqualGUID(iid, &IID_ID3D12GraphicsCommandList5)
            || IsEqualGUID(iid, &IID_ID3D12GraphicsCommandList4)
            || IsEqualGUID(iid, &IID_ID3D12GraphicsCommandList3)
            || IsEqualGUID(iid, &IID_ID3D12GraphicsCommandList2)
            || IsEqualGUID(iid, &IID_ID3D12GraphicsCommandList1)
            || IsEqualGUID(iid, &IID_ID3D12GraphicsCommandList)
            || IsEqualGUID(iid, &IID_ID3D12CommandList)
            || IsEqualGUID(iid, &IID_ID3D12DeviceChild)
            || IsEqualGUID(iid, &IID_ID3D12Object)
            || IsEqualGUID(iid, &IID_IUnknown))
    {
        ID3D12GraphicsCommandList6_AddRef(iface);
        *object = iface;
        return S_OK;
    }

    if (impl_from_ID3D12GraphicsCommandList6(iface)->device->cuda_interop_mode != VKD3D_CUDA_INTEROP_OFF
            && (IsEqualGUID(iid, &IID_ID3D12GraphicsCommandListExt_vkd3d)
                || IsEqualGUID(iid, &IID_ID3D12GraphicsCommandListExt1_vkd3d)))
    {
        struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
        ID3D12GraphicsCommandList6_AddRef(iface);
        *object = &list->ID3D12GraphicsCommandListExt1_iface;
        return S_OK;
    }

    WARN("%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid(iid));

    *object = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE d3d12_command_list_AddRef(ID3D12GraphicsCommandList6 *iface)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    unsigned int refcount = vkd3d_atomic_increment_u32(&list->refcount);

    TRACE("%p increasing refcount to %u.\n", list, refcount);

    return refcount;
}

static void vkd3d_pipeline_bindings_cleanup(struct vkd3d_pipeline_bindings *bindings)
{
    vkd3d_free(bindings->vk_uav_counter_views);
}

static ULONG STDMETHODCALLTYPE d3d12_command_list_Release(ID3D12GraphicsCommandList6 *iface)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    unsigned int refcount = vkd3d_atomic_decrement_u32(&list->refcount);

    TRACE("%p decreasing refcount to %u.\n", list, refcount);

    if (!refcount)
    {
        struct d3d12_device *device = list->device;

        vkd3d_private_store_destroy(&list->private_store);

        /* When command pool is destroyed, all command buffers are implicitly freed. */
        if (list->allocator)
        {
            struct d3d12_command_allocator *allocator = list->allocator;

            vkd3d_mutex_lock(&allocator->mutex);
            d3d12_command_allocator_remove_command_list(allocator, list);
            list->allocator = NULL;
            vkd3d_mutex_unlock(&allocator->mutex);
        }
        d3d12_command_allocator_state_release(list->allocator_state);

        vkd3d_pipeline_bindings_cleanup(&list->pipeline_bindings[VKD3D_PIPELINE_BIND_POINT_COMPUTE]);
        vkd3d_pipeline_bindings_cleanup(&list->pipeline_bindings[VKD3D_PIPELINE_BIND_POINT_GRAPHICS]);

        vkd3d_resource_list_cleanup(&list->rtv_resources_since_last_barrier);
        vkd3d_resource_list_cleanup(&list->dsv_resources_since_last_barrier);

        vkd3d_free(list);

        d3d12_device_release(device);
    }

    return refcount;
}

static HRESULT STDMETHODCALLTYPE d3d12_command_list_GetPrivateData(ID3D12GraphicsCommandList6 *iface,
        REFGUID guid, UINT *data_size, void *data)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, guid %s, data_size %p, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return vkd3d_get_private_data(&list->private_store, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_command_list_SetPrivateData(ID3D12GraphicsCommandList6 *iface,
        REFGUID guid, UINT data_size, const void *data)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, guid %s, data_size %u, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return vkd3d_set_private_data(&list->private_store, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_command_list_SetPrivateDataInterface(ID3D12GraphicsCommandList6 *iface,
        REFGUID guid, const IUnknown *data)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, guid %s, data %p.\n", iface, debugstr_guid(guid), data);

    return vkd3d_set_private_data_interface(&list->private_store, guid, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_command_list_SetName(ID3D12GraphicsCommandList6 *iface, const WCHAR *name)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, name %s.\n", iface, debugstr_w(name, list->device->wchar_size));

    return name ? S_OK : E_INVALIDARG;
}

static HRESULT STDMETHODCALLTYPE d3d12_command_list_GetDevice(ID3D12GraphicsCommandList6 *iface,
        REFIID iid, void **device)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, iid %s, device %p.\n", iface, debugstr_guid(iid), device);

    return d3d12_device_query_interface(list->device, iid, device);
}

static D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE d3d12_command_list_GetType(ID3D12GraphicsCommandList6 *iface)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p.\n", iface);

    return list->type;
}

static void d3d12_command_list_publish_mesh_batch(struct d3d12_command_list *list);

static HRESULT STDMETHODCALLTYPE d3d12_command_list_Close(ID3D12GraphicsCommandList6 *iface)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    const struct vkd3d_vk_device_procs *vk_procs;
    VkResult vr;

    TRACE("iface %p.\n", iface);

    if (!list->is_recording)
    {
        WARN("Command list is not in the recording state.\n");
        return E_FAIL;
    }

    vk_procs = &list->device->vk_procs;

    d3d12_command_list_end_current_render_pass(list);
    if (list->is_predicated)
        VK_CALL(vkCmdEndConditionalRenderingEXT(list->vk_command_buffer));

    if (list->device->checkpoint_ops)
        vkd3d_checkpoint_flush(CONTAINING_RECORD(list, struct vkd3d_checkpoint_list, list));
    if (list->device->queue_checkpoints)
        VK_CALL(vkCmdSetCheckpointNV(list->vk_command_buffer, (const void *)(list->checkpoint_id | 1)));
    {
        struct d3d12_command_allocator *allocator = list->allocator;

        if (allocator)
            vkd3d_mutex_lock(&allocator->mutex);
        if ((vr = VK_CALL(vkEndCommandBuffer(list->vk_command_buffer))) < 0)
        {
            if (allocator)
                vkd3d_mutex_unlock(&allocator->mutex);
            WARN("Failed to end command buffer, vr %d.\n", vr);
            return hresult_from_vk_result(vr);
        }

        if (list->mesh_batch.set)
            d3d12_command_list_publish_mesh_batch(list);

        if (allocator)
        {
            d3d12_command_allocator_remove_command_list(allocator, list);
            list->allocator = NULL;
        }
        list->is_recording = false;
        if (allocator)
            vkd3d_mutex_unlock(&allocator->mutex);
    }
    list->has_depth_bounds = false;

    if (!list->is_valid)
    {
        WARN("Error occurred during command list recording.\n");
        return E_INVALIDARG;
    }

    return S_OK;
}

static void d3d12_command_list_reset_state(struct d3d12_command_list *list,
        ID3D12PipelineState *initial_pipeline_state)
{
    ID3D12GraphicsCommandList6 *iface = &list->ID3D12GraphicsCommandList6_iface;

    memset(list->strides, 0, sizeof(list->strides));
    list->primitive_topology = D3D_PRIMITIVE_TOPOLOGY_POINTLIST;

    list->index_buffer_format = DXGI_FORMAT_UNKNOWN;

    memset(list->rtvs, 0, sizeof(list->rtvs));
    list->dsv = VK_NULL_HANDLE;
    list->dsv_format = VK_FORMAT_UNDEFINED;
    list->dsv_layout_mode = 0;
    list->fb_width = 0;
    list->fb_height = 0;
    list->fb_layer_count = 0;
    memset(list->rtv_resources, 0, sizeof(list->rtv_resources));
    list->dsv_resource = NULL;
    vkd3d_resource_list_clear(&list->rtv_resources_since_last_barrier);
    vkd3d_resource_list_clear(&list->dsv_resources_since_last_barrier);

    list->xfb_enabled = false;
    list->has_depth_bounds = false;
    list->is_predicated = false;
    list->has_cached_viewports = false;
    list->has_cached_scissors = false;

    list->current_framebuffer = VK_NULL_HANDLE;
    list->transfer_scratch = VK_NULL_HANDLE;
    list->transfer_scratch_size = 0;
    list->mesh_batch.set = VK_NULL_HANDLE;
    list->graphics_pipeline_state = NULL;
    memset(list->bound_pipelines, 0, sizeof(list->bound_pipelines));
    list->pso_render_pass = VK_NULL_HANDLE;
    list->current_render_pass = VK_NULL_HANDLE;

    vkd3d_pipeline_bindings_cleanup(&list->pipeline_bindings[VKD3D_PIPELINE_BIND_POINT_COMPUTE]);
    vkd3d_pipeline_bindings_cleanup(&list->pipeline_bindings[VKD3D_PIPELINE_BIND_POINT_GRAPHICS]);
    memset(list->pipeline_bindings, 0, sizeof(list->pipeline_bindings));
    list->pipeline_bindings[VKD3D_PIPELINE_BIND_POINT_GRAPHICS].vk_bind_point = VK_PIPELINE_BIND_POINT_GRAPHICS;
    list->pipeline_bindings[VKD3D_PIPELINE_BIND_POINT_COMPUTE].vk_bind_point = VK_PIPELINE_BIND_POINT_COMPUTE;

    list->state = NULL;

    memset(list->so_counter_buffers, 0, sizeof(list->so_counter_buffers));
    memset(list->so_counter_buffer_offsets, 0, sizeof(list->so_counter_buffer_offsets));

    list->descriptor_heap_count = 0;
    list->bound_cbv_srv_uav_heap = NULL;
    list->bound_sampler_heap = NULL;

    ID3D12GraphicsCommandList6_SetPipelineState(iface, initial_pipeline_state);
}

static HRESULT STDMETHODCALLTYPE d3d12_command_list_Reset(ID3D12GraphicsCommandList6 *iface,
        ID3D12CommandAllocator *allocator, ID3D12PipelineState *initial_pipeline_state)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, allocator %p, initial_pipeline_state %p.\n",
            iface, allocator, initial_pipeline_state);

    return d3d12_command_list_reset(list, allocator, initial_pipeline_state);
}

static void STDMETHODCALLTYPE d3d12_command_list_ClearState(ID3D12GraphicsCommandList6 *iface,
        ID3D12PipelineState *pipeline_state)
{
    FIXME("iface %p, pipeline_state %p stub!\n", iface, pipeline_state);
}

static bool d3d12_command_list_has_depth_stencil_view(struct d3d12_command_list *list)
{
    struct d3d12_graphics_pipeline_state *graphics;

    VKD3D_ASSERT(d3d12_pipeline_state_is_graphics(list->state));
    graphics = &list->state->u.graphics;

    return graphics->dsv_format || (d3d12_pipeline_state_has_unknown_dsv_format(list->state) && list->dsv_format);
}

static void d3d12_command_list_get_fb_extent(struct d3d12_command_list *list,
        uint32_t *width, uint32_t *height, uint32_t *layer_count)
{
    struct d3d12_graphics_pipeline_state *graphics = &list->state->u.graphics;
    struct d3d12_device *device = list->device;

    if (graphics->rt_count || d3d12_command_list_has_depth_stencil_view(list))
    {
        *width = list->fb_width;
        *height = list->fb_height;
        if (layer_count)
            *layer_count = list->fb_layer_count;
    }
    else
    {
        *width = device->vk_info.device_limits.maxFramebufferWidth;
        *height = device->vk_info.device_limits.maxFramebufferHeight;
        if (layer_count)
            *layer_count = 1;
    }
}

static VkFramebuffer d3d12_command_list_get_cached_framebuffer(struct d3d12_command_list *list,
        VkRenderPass render_pass, const VkImageView *views, unsigned int view_count,
        uint32_t width, uint32_t height, uint32_t layers)
{
    struct d3d12_device *device = list->device;
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    struct VkFramebufferCreateInfo fb_desc;
    VkFramebuffer vk_framebuffer, evicted = VK_NULL_HANDLE;
    uint64_t h;
    unsigned int i, b0, b1;
    VkResult vr;

    if (!device->dev_fb_cache)
    {
        fb_desc.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fb_desc.pNext = NULL;
        fb_desc.flags = 0;
        fb_desc.renderPass = render_pass;
        fb_desc.attachmentCount = view_count;
        fb_desc.pAttachments = views;
        fb_desc.width = width;
        fb_desc.height = height;
        fb_desc.layers = layers;
        if ((vr = VK_CALL(vkCreateFramebuffer(device->vk_device, &fb_desc, NULL, &vk_framebuffer))) < 0)
            return VK_NULL_HANDLE;
        if (!d3d12_command_allocator_add_framebuffer(list->allocator, vk_framebuffer))
        {
            VK_CALL(vkDestroyFramebuffer(device->vk_device, vk_framebuffer, NULL));
            return VK_NULL_HANDLE;
        }
        return vk_framebuffer;
    }

    h = ((uint64_t)(uintptr_t)render_pass >> 4) ^ ((uint64_t)width << 16)
            ^ ((uint64_t)height << 32) ^ ((uint64_t)layers << 48) ^ view_count;
    for (i = 0; i < view_count; ++i)
        h = h * 0x9e3779b97f4a7c15ull ^ (uint64_t)(uintptr_t)views[i];
    b0 = (unsigned int)((h ^ (h >> 32)) & (VKD3D_DEV_FB_CACHE_SIZE - 1u));
    b1 = b0 ^ 1u;

    vkd3d_mutex_lock(&device->fb_cache_mutex);
    for (i = 0; i < 2; ++i)
    {
        struct vkd3d_fb_cache_entry *ce = &device->dev_fb_cache[i ? b1 : b0];
        if (ce->framebuffer && ce->render_pass == render_pass
                && ce->width == width && ce->height == height
                && ce->layers == layers && ce->view_count == view_count
                && (!view_count || !memcmp(ce->views, views, view_count * sizeof(*views))))
        {
            vk_framebuffer = ce->framebuffer;
            vkd3d_mutex_unlock(&device->fb_cache_mutex);
            return vk_framebuffer;
        }
    }
    vkd3d_mutex_unlock(&device->fb_cache_mutex);

    fb_desc.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fb_desc.pNext = NULL;
    fb_desc.flags = 0;
    fb_desc.renderPass = render_pass;
    fb_desc.attachmentCount = view_count;
    fb_desc.pAttachments = views;
    fb_desc.width = width;
    fb_desc.height = height;
    fb_desc.layers = layers;
    if ((vr = VK_CALL(vkCreateFramebuffer(device->vk_device, &fb_desc, NULL, &vk_framebuffer))) < 0)
    {
        WARN("Failed to create Vulkan framebuffer, vr %d.\n", vr);
        return VK_NULL_HANDLE;
    }

    vkd3d_mutex_lock(&device->fb_cache_mutex);
    {
        struct vkd3d_fb_cache_entry *ce0 = &device->dev_fb_cache[b0];
        struct vkd3d_fb_cache_entry *ce1 = &device->dev_fb_cache[b1];
        struct vkd3d_fb_cache_entry *dst;
        for (i = 0; i < 2; ++i)
        {
            struct vkd3d_fb_cache_entry *ce = i ? ce1 : ce0;
            if (ce->framebuffer && ce->render_pass == render_pass
                    && ce->width == width && ce->height == height
                    && ce->layers == layers && ce->view_count == view_count
                    && (!view_count || !memcmp(ce->views, views, view_count * sizeof(*views))))
            {
                VkFramebuffer existing = ce->framebuffer;
                vkd3d_mutex_unlock(&device->fb_cache_mutex);
                VK_CALL(vkDestroyFramebuffer(device->vk_device, vk_framebuffer, NULL));
                return existing;
            }
        }
        dst = !ce0->framebuffer ? ce0 : !ce1->framebuffer ? ce1 : ce0;
        if (dst->framebuffer)
            evicted = dst->framebuffer;
        else
            __atomic_add_fetch(&device->dev_fb_cache_live, 1, __ATOMIC_RELEASE);
        dst->render_pass = render_pass;
        dst->framebuffer = vk_framebuffer;
        dst->width = width;
        dst->height = height;
        dst->layers = layers;
        dst->view_count = view_count;
        if (view_count)
            memcpy(dst->views, views, view_count * sizeof(*views));
    }
    vkd3d_mutex_unlock(&device->fb_cache_mutex);

    /* Keep any evicted framebuffer alive until this allocator finishes executing. */
    if (evicted && !d3d12_command_allocator_add_framebuffer(list->allocator, evicted))
        VK_CALL(vkDestroyFramebuffer(device->vk_device, evicted, NULL));
    return vk_framebuffer;
}

static bool d3d12_command_list_update_current_framebuffer(struct d3d12_command_list *list)
{
    VkImageView views[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 1];
    struct d3d12_graphics_pipeline_state *graphics;
    uint32_t width, height, layers;
    VkFramebuffer vk_framebuffer;
    unsigned int view_count;
    unsigned int i;

    if (list->current_framebuffer != VK_NULL_HANDLE)
        return true;

    graphics = &list->state->u.graphics;

    for (i = 0, view_count = 0; i < graphics->rt_count; ++i)
    {
        if (graphics->null_attachment_mask & (1u << i))
        {
            if (list->rtvs[i])
                WARN("Expected NULL RTV for attachment %u.\n", i);
            continue;
        }

        if (!list->rtvs[i])
        {
            FIXME("Invalid RTV for attachment %u.\n", i);
            return false;
        }

        views[view_count++] = list->rtvs[i];
    }

    if (d3d12_command_list_has_depth_stencil_view(list))
    {
        if (!(views[view_count++] = list->dsv))
        {
            FIXME("Invalid DSV.\n");
            return false;
        }
    }

    d3d12_command_list_get_fb_extent(list, &width, &height, &layers);
    vk_framebuffer = d3d12_command_list_get_cached_framebuffer(list,
            list->pso_render_pass, views, view_count, width, height, layers);
    if (vk_framebuffer == VK_NULL_HANDLE)
        return false;
    list->current_framebuffer = vk_framebuffer;
    return true;
}

static bool d3d12_command_list_update_compute_pipeline(struct d3d12_command_list *list)
{
    if (!d3d12_pipeline_state_is_compute(list->state))
    {
        WARN("Pipeline state %p is not a compute pipeline.\n", list->state);
        return false;
    }

    d3d12_command_list_bind_pipeline(list, VKD3D_PIPELINE_BIND_POINT_COMPUTE, list->state->u.compute.vk_pipeline);

    return true;
}

static bool d3d12_command_list_update_graphics_pipeline(struct d3d12_command_list *list)
{
    VkRenderPass vk_render_pass;
    VkPipeline vk_pipeline;

    if (list->graphics_pipeline_state && list->graphics_pipeline_state == list->state)
        return true;

    if (!d3d12_pipeline_state_is_graphics(list->state))
    {
        WARN("Pipeline state %p is not a graphics pipeline.\n", list->state);
        return false;
    }

    if (!(vk_pipeline = d3d12_pipeline_state_get_or_create_pipeline(list->state,
            list->primitive_topology, list->strides, list->dsv_format, &vk_render_pass)))
        return false;

    if (list->dsv_layout_mode && d3d12_command_list_has_depth_stencil_view(list))
    {
        if (FAILED(d3d12_graphics_pipeline_state_get_render_pass(&list->state->u.graphics,
                list->device, list->dsv_format, list->dsv_layout_mode, &vk_render_pass)))
            return false;
    }

    /* The render pass cache ensures that we use the same Vulkan render pass
     * object for compatible render passes. */
    if (list->pso_render_pass != vk_render_pass)
    {
        list->pso_render_pass = vk_render_pass;
        d3d12_command_list_invalidate_current_framebuffer(list);
        d3d12_command_list_invalidate_current_render_pass(list);
    }

    d3d12_command_list_bind_pipeline(list, VKD3D_PIPELINE_BIND_POINT_GRAPHICS, vk_pipeline);
    list->graphics_pipeline_state = list->state;

    return true;
}

static bool d3d12_command_allocator_retain_sampler_signature(struct d3d12_command_allocator *allocator,
        struct d3d12_root_signature *signature)
{
    size_t i;

    for (i = allocator->static_sampler_signature_count; i; --i)
        if (allocator->static_sampler_signatures[i - 1] == signature)
            return true;

    /* A closed list can execute again until its allocator is reset. Hold
     * the set, its layout and its immutable samplers for that whole lifetime. */
    if (!vkd3d_array_reserve((void **)&allocator->static_sampler_signatures, &allocator->static_sampler_signatures_size,
            allocator->static_sampler_signature_count + 1, sizeof(*allocator->static_sampler_signatures)))
        return false;
    d3d12_root_signature_incref(signature);
    allocator->static_sampler_signatures[allocator->static_sampler_signature_count++] = signature;
    return true;
}

static void d3d12_command_list_prepare_descriptors(struct d3d12_command_list *list,
        enum vkd3d_pipeline_bind_point bind_point)
{
    struct vkd3d_pipeline_bindings *bindings = &list->pipeline_bindings[bind_point];
    unsigned int variable_binding_size, unbounded_offset, table_index, heap_size, i;
    const struct d3d12_root_signature *root_signature = bindings->root_signature;
    const struct d3d12_descriptor_set_layout *layout;
    const struct d3d12_desc *base_descriptor;
    VkDescriptorSet vk_descriptor_set;

    if (bindings->descriptor_set_count && !bindings->in_use)
        return;

    /* We cannot modify bound descriptor sets. We need a new descriptor set if
     * we are about to update resource bindings.
     *
     * The Vulkan spec says:
     *
     *   "The descriptor set contents bound by a call to
     *   vkCmdBindDescriptorSets may be consumed during host execution of the
     *   command, or during shader execution of the resulting draws, or any
     *   time in between. Thus, the contents must not be altered (overwritten
     *   by an update command, or freed) between when the command is recorded
     *   and when the command completes executing on the queue."
     */
    bindings->descriptor_set_count = 0;
    for (i = root_signature->main_set; i < root_signature->vk_set_count; ++i)
    {
        if (root_signature->static_sampler_set && i == root_signature->static_sampler_set_index
                && d3d12_command_allocator_retain_sampler_signature(list->allocator, (struct d3d12_root_signature *)root_signature))
        {
            bindings->descriptor_sets[bindings->descriptor_set_count++] = root_signature->static_sampler_set;
            continue;
        }
        layout = &root_signature->descriptor_set_layouts[i];
        unbounded_offset = layout->unbounded_offset;
        table_index = layout->table_index;
        variable_binding_size = 0;

        if (unbounded_offset != UINT_MAX
                /* Descriptors may not be set, eg. WoW. */
                && (base_descriptor = bindings->descriptor_tables[table_index]))
        {
            heap_size = d3d12_desc_heap_range_size(base_descriptor);

            if (heap_size < unbounded_offset)
                WARN("Descriptor heap size %u is less than the offset %u of an unbounded range in table %u, "
                        "vk set %u.\n", heap_size, unbounded_offset, table_index, i);
            else
                variable_binding_size = heap_size - unbounded_offset;
        }

        vk_descriptor_set = d3d12_command_allocator_allocate_descriptor_set(list->allocator,
                layout->descriptor_type, layout->descriptor_count + variable_binding_size, layout->vk_layout,
                variable_binding_size, unbounded_offset != UINT_MAX);
        bindings->descriptor_sets[bindings->descriptor_set_count++] = vk_descriptor_set;
    }

    bindings->in_use = false;

    bindings->descriptor_table_dirty_mask |= bindings->descriptor_table_active_mask & root_signature->descriptor_table_mask;
    bindings->push_descriptor_dirty_mask |= bindings->push_descriptor_active_mask & root_signature->push_descriptor_mask;
}

static bool vk_write_descriptor_set_from_d3d12_desc(VkWriteDescriptorSet *vk_descriptor_write,
        VkDescriptorImageInfo *vk_image_info, const struct d3d12_desc *descriptor,
        const struct d3d12_root_descriptor_table_range *range, VkDescriptorSet *vk_descriptor_sets,
        unsigned int index, bool use_array)
{
    uint32_t descriptor_range_magic = range->descriptor_magic;
    union d3d12_desc_object u = descriptor->s.u;
    uint32_t vk_binding = range->binding;
    VkDescriptorType vk_descriptor_type;
    uint32_t set = range->set;

    if (!u.header || u.header->magic != descriptor_range_magic)
        return false;

    vk_descriptor_type = u.header->vk_descriptor_type;

    vk_descriptor_write->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    vk_descriptor_write->pNext = NULL;
    vk_descriptor_write->dstSet = vk_descriptor_sets[set];
    vk_descriptor_write->dstBinding = use_array ? vk_binding : vk_binding + index;
    vk_descriptor_write->dstArrayElement = use_array ? index : 0;
    vk_descriptor_write->descriptorCount = 1;
    vk_descriptor_write->descriptorType = vk_descriptor_type;
    vk_descriptor_write->pImageInfo = NULL;
    vk_descriptor_write->pBufferInfo = NULL;
    vk_descriptor_write->pTexelBufferView = NULL;

    switch (u.header->magic)
    {
        case VKD3D_DESCRIPTOR_MAGIC_CBV:
            vk_descriptor_write->pBufferInfo = &u.cb_desc->vk_cbv_info;
            break;

        case VKD3D_DESCRIPTOR_MAGIC_SRV:
        case VKD3D_DESCRIPTOR_MAGIC_UAV:
            /* We use separate bindings for buffer and texture SRVs/UAVs.
             * See d3d12_root_signature_init(). For unbounded ranges the
             * descriptors exist in two consecutive sets, otherwise they occur
             * as consecutive ranges within a set. */
            if (vk_descriptor_type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
            {
                vk_descriptor_write->pBufferInfo = &u.cb_desc->vk_cbv_info;
                break;
            }
            if (vk_descriptor_type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER
                    || vk_descriptor_type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER)
            {
                vk_descriptor_write->pTexelBufferView = &u.view->v.u.vk_buffer_view;
                break;
            }

            vk_descriptor_write->dstSet = vk_descriptor_sets[range->image_set];
            vk_descriptor_write->dstBinding = use_array ? range->image_binding : range->image_binding + index;

            vk_image_info->sampler = VK_NULL_HANDLE;
            vk_image_info->imageView = u.view->v.u.vk_image_view;
            vk_image_info->imageLayout = u.header->magic == VKD3D_DESCRIPTOR_MAGIC_SRV
                    ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;

            vk_descriptor_write->pImageInfo = vk_image_info;
            break;

        case VKD3D_DESCRIPTOR_MAGIC_SAMPLER:
            vk_image_info->sampler = u.view->v.u.vk_sampler;
            vk_image_info->imageView = VK_NULL_HANDLE;
            vk_image_info->imageLayout = VK_IMAGE_LAYOUT_UNDEFINED;

            vk_descriptor_write->pImageInfo = vk_image_info;
            break;

        default:
            ERR("Invalid descriptor %#x.\n", u.header->magic);
            return false;
    }

    return true;
}

static void d3d12_command_list_update_descriptor_table(struct d3d12_command_list *list,
        enum vkd3d_pipeline_bind_point bind_point, unsigned int index, struct d3d12_desc *base_descriptor)
{
    struct vkd3d_pipeline_bindings *bindings = &list->pipeline_bindings[bind_point];
    struct VkWriteDescriptorSet descriptor_writes[24], *current_descriptor_write;
    const struct d3d12_root_signature *root_signature = bindings->root_signature;
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    struct VkDescriptorImageInfo image_infos[24], *current_image_info;
    const struct d3d12_root_descriptor_table *descriptor_table;
    const struct d3d12_pipeline_state *state = list->state;
    const struct d3d12_root_descriptor_table_range *range;
    VkDevice vk_device = list->device->vk_device;
    unsigned int i, j, k, descriptor_count;
    struct d3d12_desc *descriptor;
    unsigned int write_count = 0;
    bool unbounded = false;

    descriptor_table = root_signature_get_descriptor_table(root_signature, index);

    current_descriptor_write = descriptor_writes;
    current_image_info = image_infos;
    for (i = 0; i < descriptor_table->range_count; ++i)
    {
        range = &descriptor_table->ranges[i];

        /* The first unbounded range of each type is written until the heap end is reached. Do not repeat. */
        if (unbounded && i && range->type == descriptor_table->ranges[i - 1].type)
            continue;

        descriptor = base_descriptor + range->offset;

        descriptor_count = range->descriptor_count;
        if ((unbounded = descriptor_count == UINT_MAX))
        {
            descriptor_count = d3d12_desc_heap_range_size(descriptor);

            if (descriptor_count > range->vk_binding_count)
            {
                MESSAGE("Heap descriptor count %u exceeds maximum Vulkan count %u. Reducing to the Vulkan maximum.\n",
                        descriptor_count, range->vk_binding_count);
                descriptor_count = range->vk_binding_count;
            }
        }

        for (j = 0; j < descriptor_count; ++j, ++descriptor)
        {
            unsigned int register_idx = range->base_register_idx + j;
            union d3d12_desc_object u = descriptor->s.u;
            VkBufferView vk_counter_view;

            vk_counter_view = (u.header && u.header->magic == VKD3D_DESCRIPTOR_MAGIC_UAV
                    && u.header->vk_descriptor_type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && u.view->v.counter_view)
                    ? u.view->v.counter_view->v.u.vk_buffer_view : VK_NULL_HANDLE;

            /* Track UAV counters. */
            if (range->descriptor_magic == VKD3D_DESCRIPTOR_MAGIC_UAV)
            {
                for (k = 0; k < state->uav_counters.binding_count; ++k)
                {
                    if (state->uav_counters.bindings[k].register_space == range->register_space
                            && state->uav_counters.bindings[k].register_index == register_idx)
                    {
                        if (bindings->vk_uav_counter_views[k] != vk_counter_view)
                            bindings->uav_counters_dirty = true;
                        bindings->vk_uav_counter_views[k] = vk_counter_view;
                        break;
                    }
                }
            }

            /* Not all descriptors are necessarily populated if the range is unbounded. */
            if (!u.header)
                continue;

            if (!vk_write_descriptor_set_from_d3d12_desc(current_descriptor_write, current_image_info,
                    descriptor, range, bindings->descriptor_sets, j, root_signature->use_descriptor_arrays))
                continue;

            ++write_count;
            ++current_descriptor_write;
            ++current_image_info;

            if (write_count == ARRAY_SIZE(descriptor_writes))
            {
                VK_CALL(vkUpdateDescriptorSets(vk_device, write_count, descriptor_writes, 0, NULL));
                write_count = 0;
                current_descriptor_write = descriptor_writes;
                current_image_info = image_infos;
            }
        }
    }

    VK_CALL(vkUpdateDescriptorSets(vk_device, write_count, descriptor_writes, 0, NULL));
}

static bool vk_write_descriptor_set_from_root_descriptor(VkWriteDescriptorSet *vk_descriptor_write,
        const struct d3d12_root_parameter *root_parameter, const VkDescriptorSet *vk_descriptor_sets,
        VkBufferView *vk_buffer_view, const VkDescriptorBufferInfo *vk_buffer_info)
{
    const struct d3d12_root_descriptor *root_descriptor;
    VkDescriptorSet vk_descriptor_set;

    switch (root_parameter->parameter_type)
    {
        case D3D12_ROOT_PARAMETER_TYPE_CBV:
            vk_descriptor_write->descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            break;
        case D3D12_ROOT_PARAMETER_TYPE_SRV:
            vk_descriptor_write->descriptorType = vk_buffer_info
                    ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
            break;
        case D3D12_ROOT_PARAMETER_TYPE_UAV:
            vk_descriptor_write->descriptorType = vk_buffer_info
                    ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
            break;
        default:
            ERR("Invalid root descriptor %#x.\n", root_parameter->parameter_type);
            return false;
    }

    root_descriptor = &root_parameter->u.descriptor;
    vk_descriptor_set = vk_descriptor_sets ? vk_descriptor_sets[root_descriptor->set] : VK_NULL_HANDLE;

    vk_descriptor_write->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    vk_descriptor_write->pNext = NULL;
    vk_descriptor_write->dstSet = vk_descriptor_set;
    vk_descriptor_write->dstBinding = root_descriptor->binding;
    vk_descriptor_write->dstArrayElement = 0;
    vk_descriptor_write->descriptorCount = 1;
    vk_descriptor_write->pImageInfo = NULL;
    vk_descriptor_write->pBufferInfo = vk_buffer_info;
    vk_descriptor_write->pTexelBufferView = vk_buffer_view;

    return true;
}

static void d3d12_command_list_update_push_descriptors(struct d3d12_command_list *list,
        enum vkd3d_pipeline_bind_point bind_point)
{
    struct vkd3d_pipeline_bindings *bindings = &list->pipeline_bindings[bind_point];
    VkWriteDescriptorSet descriptor_writes[ARRAY_SIZE(bindings->push_descriptors)] = {0};
    VkDescriptorBufferInfo buffer_infos[ARRAY_SIZE(bindings->push_descriptors)] = {0};
    const struct d3d12_root_signature *root_signature = bindings->root_signature;
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    const struct d3d12_root_parameter *root_parameter;
    struct vkd3d_push_descriptor *push_descriptor;
    struct d3d12_device *device = list->device;
    VkDescriptorBufferInfo *vk_buffer_info;
    unsigned int i, descriptor_count = 0;
    VkBufferView *vk_buffer_view;

    if (!bindings->push_descriptor_dirty_mask)
        return;

    for (i = 0; i < ARRAY_SIZE(bindings->push_descriptors); ++i)
    {
        if (!(bindings->push_descriptor_dirty_mask & (1u << i)))
            continue;

        root_parameter = root_signature_get_root_descriptor(root_signature, i);
        push_descriptor = &bindings->push_descriptors[i];

        if (root_parameter->parameter_type == D3D12_ROOT_PARAMETER_TYPE_CBV
                || ((root_parameter->parameter_type == D3D12_ROOT_PARAMETER_TYPE_SRV
                        || root_parameter->parameter_type == D3D12_ROOT_PARAMETER_TYPE_UAV)
                    && root_signature->ssbo_root_srv))
        {
            vk_buffer_view = NULL;
            vk_buffer_info = &buffer_infos[descriptor_count];
            vk_buffer_info->buffer = push_descriptor->u.cbv.vk_buffer;
            vk_buffer_info->offset = push_descriptor->u.cbv.offset;
            vk_buffer_info->range = push_descriptor->u.cbv.range;
        }
        else
        {
            vk_buffer_view = &push_descriptor->u.vk_buffer_view;
            vk_buffer_info = NULL;
        }

        if (!vk_write_descriptor_set_from_root_descriptor(&descriptor_writes[descriptor_count],
                root_parameter, bindings->descriptor_sets, vk_buffer_view, vk_buffer_info))
            continue;

        ++descriptor_count;
    }

    VK_CALL(vkUpdateDescriptorSets(device->vk_device, descriptor_count, descriptor_writes, 0, NULL));
    bindings->push_descriptor_dirty_mask = 0;
}

static void d3d12_command_list_update_uav_counter_descriptors(struct d3d12_command_list *list,
        enum vkd3d_pipeline_bind_point bind_point)
{
    struct vkd3d_pipeline_bindings *bindings = &list->pipeline_bindings[bind_point];
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    const struct d3d12_pipeline_state *state = list->state;
    VkDevice vk_device = list->device->vk_device;
    VkWriteDescriptorSet *vk_descriptor_writes;
    VkDescriptorSet vk_descriptor_set;
    unsigned int uav_counter_count;
    unsigned int i;

    if (!state || !bindings->uav_counters_dirty)
        return;

    uav_counter_count = state->uav_counters.binding_count;
    if (!(vk_descriptor_writes = vkd3d_calloc(uav_counter_count, sizeof(*vk_descriptor_writes))))
        return;
    if (!(vk_descriptor_set = d3d12_command_allocator_allocate_descriptor_set(list->allocator,
            VKD3D_SHADER_DESCRIPTOR_TYPE_UAV, uav_counter_count, state->uav_counters.vk_set_layout, 0, false)))
        goto done;

    for (i = 0; i < uav_counter_count; ++i)
    {
        const struct vkd3d_shader_uav_counter_binding *uav_counter = &state->uav_counters.bindings[i];
        const VkBufferView *vk_uav_counter_views = bindings->vk_uav_counter_views;

        VKD3D_ASSERT(vk_uav_counter_views[i]);

        vk_descriptor_writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        vk_descriptor_writes[i].pNext = NULL;
        vk_descriptor_writes[i].dstSet = vk_descriptor_set;
        vk_descriptor_writes[i].dstBinding = uav_counter->binding.binding;
        vk_descriptor_writes[i].dstArrayElement = 0;
        vk_descriptor_writes[i].descriptorCount = 1;
        vk_descriptor_writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
        vk_descriptor_writes[i].pImageInfo = NULL;
        vk_descriptor_writes[i].pBufferInfo = NULL;
        vk_descriptor_writes[i].pTexelBufferView = &vk_uav_counter_views[i];
    }

    VK_CALL(vkUpdateDescriptorSets(vk_device, uav_counter_count, vk_descriptor_writes, 0, NULL));

    VK_CALL(vkCmdBindDescriptorSets(list->vk_command_buffer, bindings->vk_bind_point,
            state->uav_counters.vk_pipeline_layout, state->uav_counters.set_index, 1, &vk_descriptor_set, 0, NULL));

    bindings->uav_counters_dirty = false;

done:
    vkd3d_free(vk_descriptor_writes);
}

static void d3d12_command_list_update_virtual_descriptors(struct d3d12_command_list *list,
        enum vkd3d_pipeline_bind_point bind_point)
{
    struct vkd3d_pipeline_bindings *bindings = &list->pipeline_bindings[bind_point];
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    const struct d3d12_root_signature *rs = bindings->root_signature;
    struct d3d12_desc *base_descriptor;
    unsigned int i;

    if (!rs || !rs->vk_set_count)
        return;

    if (bindings->descriptor_table_dirty_mask || bindings->push_descriptor_dirty_mask)
        d3d12_command_list_prepare_descriptors(list, bind_point);

    for (i = 0; i < ARRAY_SIZE(bindings->descriptor_tables); ++i)
    {
        if (bindings->descriptor_table_dirty_mask & ((uint64_t)1 << i))
        {
            if ((base_descriptor = bindings->descriptor_tables[i]))
                d3d12_command_list_update_descriptor_table(list, bind_point, i, base_descriptor);
            else
                WARN("Descriptor table %u is not set.\n", i);
        }
    }
    bindings->descriptor_table_dirty_mask = 0;

    d3d12_command_list_update_push_descriptors(list, bind_point);

    if (bindings->descriptor_set_count)
    {
        VK_CALL(vkCmdBindDescriptorSets(list->vk_command_buffer, bindings->vk_bind_point,
                rs->vk_pipeline_layout, rs->main_set, bindings->descriptor_set_count, bindings->descriptor_sets,
                0, NULL));
        bindings->in_use = true;
    }

    d3d12_command_list_update_uav_counter_descriptors(list, bind_point);
}

static unsigned int d3d12_command_list_bind_descriptor_table(struct d3d12_command_list *list,
        struct vkd3d_pipeline_bindings *bindings, unsigned int index,
        struct d3d12_descriptor_heap **cbv_srv_uav_heap, struct d3d12_descriptor_heap **sampler_heap)
{
    struct d3d12_descriptor_heap *heap;
    const struct d3d12_desc *desc;
    unsigned int offset;

    if (!(desc = bindings->descriptor_tables[index]))
        return 0;

    /* AMD, Nvidia and Intel drivers on Windows work if SetDescriptorHeaps()
     * is not called, so we bind heaps from the tables instead. No NULL check is
     * needed here because it's checked when descriptor tables are set. */
    heap = d3d12_desc_get_descriptor_heap(desc);
    offset = desc->index;

    if (heap->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
    {
        if (*cbv_srv_uav_heap)
        {
            if (heap == *cbv_srv_uav_heap)
                return offset;
            /* This occurs occasionally in Rise of the Tomb Raider apparently due to a race
             * condition (one of several), but adding a mutex for table updates has no effect. */
            WARN("List %p uses descriptors from more than one CBV/SRV/UAV heap.\n", list);
        }
        *cbv_srv_uav_heap = heap;
    }
    else
    {
        if (*sampler_heap)
        {
            if (heap == *sampler_heap)
                return offset;
            WARN("List %p uses descriptors from more than one sampler heap.\n", list);
        }
        *sampler_heap = heap;
    }

    return offset;
}

static void d3d12_command_list_update_descriptor_tables(struct d3d12_command_list *list,
        struct vkd3d_pipeline_bindings *bindings, struct d3d12_descriptor_heap **cbv_srv_uav_heap,
        struct d3d12_descriptor_heap **sampler_heap)
{
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    const struct d3d12_root_signature *rs = bindings->root_signature;
    unsigned int offsets[D3D12_MAX_ROOT_COST];
    uint64_t mask = rs->descriptor_table_mask;
    unsigned int j = 0;

    while (mask)
    {
        unsigned int i = __builtin_ctzll(mask);
        mask &= mask - 1;
        offsets[j] = d3d12_command_list_bind_descriptor_table(list, bindings, i,
                cbv_srv_uav_heap, sampler_heap);
        if (bindings->scarlett_descriptor_tables && bindings->guest_descriptor_tables[i])
            offsets[j] = bindings->guest_descriptor_tables[i] - 1;
        ++j;
    }
    if (j)
    {
        VK_CALL(vkCmdPushConstants(list->vk_command_buffer, rs->vk_pipeline_layout, VK_SHADER_STAGE_ALL,
                rs->descriptor_table_offset, j * sizeof(uint32_t), offsets));
    }
}

static bool contains_heap(struct d3d12_descriptor_heap **heap_array, unsigned int count,
        const struct d3d12_descriptor_heap *query)
{
    unsigned int i;

    for (i = 0; i < count; ++i)
        if (heap_array[i] == query)
            return true;
    return false;
}

static void command_list_add_descriptor_heap(struct d3d12_command_list *list, struct d3d12_descriptor_heap *heap)
{
    if (!list->device->use_vk_heaps)
        return;

    if (!contains_heap(list->descriptor_heaps, list->descriptor_heap_count, heap))
    {
        if (list->descriptor_heap_count == ARRAY_SIZE(list->descriptor_heaps))
        {
            /* Descriptors can be written after binding. */
            FIXME("Flushing descriptor updates while list %p is not closed.\n", list);
            vkd3d_mutex_lock(&heap->vk_sets_mutex);
            d3d12_desc_flush_vk_heap_updates_locked(heap, list->device);
            vkd3d_mutex_unlock(&heap->vk_sets_mutex);
            if (d3d12_device_defer_retirements(list->device))
                d3d12_device_schedule_retirements(list->device);
            return;
        }
        list->descriptor_heaps[list->descriptor_heap_count++] = heap;
    }
}

static void d3d12_command_list_bind_descriptor_heap(struct d3d12_command_list *list,
        enum vkd3d_pipeline_bind_point bind_point, struct d3d12_descriptor_heap *heap)
{
    struct vkd3d_pipeline_bindings *bindings = &list->pipeline_bindings[bind_point];
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    const struct d3d12_root_signature *rs = bindings->root_signature;
    enum vkd3d_vk_descriptor_set_index set;

    if (!heap)
        return;

    if (heap->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
    {
        if (heap->serial_id == bindings->cbv_srv_uav_heap_id)
            return;
        bindings->cbv_srv_uav_heap_id = heap->serial_id;
    }
    else
    {
        if (heap->serial_id == bindings->sampler_heap_id)
            return;
        bindings->sampler_heap_id = heap->serial_id;
    }

    if (!list->device->vk_info.EXT_descriptor_indexing)
        vkd3d_mutex_lock(&heap->vk_sets_mutex);

    for (set = 0; set < ARRAY_SIZE(heap->vk_descriptor_sets); ++set)
    {
        VkDescriptorSet vk_descriptor_set = heap->vk_descriptor_sets[set].vk_set;

        /* Null vk_set_layout means set 0 uses mutable descriptors, and this set is unused. */
        if (!vk_descriptor_set || !list->device->vk_descriptor_heap_layouts[set].vk_set_layout)
            continue;

        VK_CALL(vkCmdBindDescriptorSets(list->vk_command_buffer, bindings->vk_bind_point, rs->vk_pipeline_layout,
                rs->vk_set_count + set, 1, &vk_descriptor_set, 0, NULL));
    }

    if (heap->sampled_set && rs->sampled_set_index)
        VK_CALL(vkCmdBindDescriptorSets(list->vk_command_buffer, bindings->vk_bind_point, rs->vk_pipeline_layout,
                rs->sampled_set_index, 1, &heap->sampled_set, 0, NULL));

    if (!list->device->vk_info.EXT_descriptor_indexing)
        vkd3d_mutex_unlock(&heap->vk_sets_mutex);
}

static void d3d12_command_list_update_heap_descriptors(struct d3d12_command_list *list,
        enum vkd3d_pipeline_bind_point bind_point)
{
    struct vkd3d_pipeline_bindings *bindings = &list->pipeline_bindings[bind_point];
    struct d3d12_descriptor_heap *cbv_srv_uav_heap = NULL, *sampler_heap = NULL;
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    const struct d3d12_root_signature *rs = bindings->root_signature;
    bool scarlett_descriptor_tables = list->state && list->state->scarlett_descriptor_tables;

    if (!rs)
        return;

    if (bindings->scarlett_descriptor_tables != scarlett_descriptor_tables)
    {
        bindings->scarlett_descriptor_tables = scarlett_descriptor_tables;
        bindings->descriptor_table_dirty_mask |= bindings->descriptor_table_active_mask & rs->descriptor_table_mask;
        TRACE("List %p uses %s descriptor table bases.\n", list, scarlett_descriptor_tables ? "Scarlett" : "host");
    }
    /* With native heaps, changing a table base only updates push constants
     * and heap bindings. The ordinary sets contain static samplers or root
     * descriptors and need replacing only when their contents change. */
    if (bindings->push_descriptor_dirty_mask
            || (!bindings->descriptor_set_count && rs->main_set < rs->vk_set_count))
        d3d12_command_list_prepare_descriptors(list, bind_point);
    if (bindings->descriptor_table_dirty_mask)
    {
        struct vkd3d_pipeline_bindings *other = &list->pipeline_bindings[bind_point == VKD3D_PIPELINE_BIND_POINT_COMPUTE
                ? VKD3D_PIPELINE_BIND_POINT_GRAPHICS : VKD3D_PIPELINE_BIND_POINT_COMPUTE];

        d3d12_command_list_update_descriptor_tables(list, bindings, &cbv_srv_uav_heap, &sampler_heap);
        /* Table offsets are pushed for all stages. Restore the other bind
         * point's offsets before it runs with a different addressing mode. */
        if (other->scarlett_descriptor_tables != bindings->scarlett_descriptor_tables && other->root_signature)
            other->descriptor_table_dirty_mask |= other->descriptor_table_active_mask & other->root_signature->descriptor_table_mask;
    }
    bindings->descriptor_table_dirty_mask = 0;

    d3d12_command_list_update_push_descriptors(list, bind_point);

    if (bindings->descriptor_set_count && !bindings->in_use)
    {
        VK_CALL(vkCmdBindDescriptorSets(list->vk_command_buffer, bindings->vk_bind_point, rs->vk_pipeline_layout,
                rs->main_set, bindings->descriptor_set_count, bindings->descriptor_sets, 0, NULL));
        bindings->in_use = true;
    }

    if (rs->internal_compute_only)
    {
        struct vkd3d_pipeline_bindings *graphics = &list->pipeline_bindings[VKD3D_PIPELINE_BIND_POINT_GRAPHICS];

        /* Some drivers share push constant storage across bind points.
         * Re-push the table bases before drawing, with the same bound sets. */
        if (graphics->root_signature)
            graphics->descriptor_table_dirty_mask |= graphics->descriptor_table_active_mask
                    & graphics->root_signature->descriptor_table_mask;
        return;
    }

    if (!cbv_srv_uav_heap && list->bound_cbv_srv_uav_heap)
        cbv_srv_uav_heap = list->bound_cbv_srv_uav_heap;
    if (!sampler_heap && list->bound_sampler_heap)
        sampler_heap = list->bound_sampler_heap;

    d3d12_command_list_bind_descriptor_heap(list, bind_point, cbv_srv_uav_heap);
    d3d12_command_list_bind_descriptor_heap(list, bind_point, sampler_heap);
}

static void d3d12_command_list_update_descriptors(struct d3d12_command_list *list,
        enum vkd3d_pipeline_bind_point bind_point)
{
    const struct vkd3d_pipeline_bindings *bindings = &list->pipeline_bindings[bind_point];
    const struct d3d12_root_signature *rs = bindings->root_signature;

    if (list->device->use_vk_heaps)
        d3d12_command_list_update_heap_descriptors(list, bind_point);
    else
        d3d12_command_list_update_virtual_descriptors(list, bind_point);

    /* Graphics and compute have independent root arguments. Push the offsets
     * with their consumer, since the ALL stage range is shared by both. */
    if (rs && rs->ssbo_root_srv && rs->root_descriptor_count)
    {
        const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;

        VK_CALL(vkCmdPushConstants(list->vk_command_buffer, rs->vk_pipeline_layout,
                VK_SHADER_STAGE_ALL, rs->root_bias_offset,
                rs->root_descriptor_count * sizeof(uint32_t), bindings->root_bias));
    }
}

static bool d3d12_command_list_update_compute_state(struct d3d12_command_list *list)
{
    d3d12_command_list_end_current_render_pass(list);

    if (!d3d12_command_list_update_compute_pipeline(list))
        return false;

    d3d12_command_list_update_descriptors(list, VKD3D_PIPELINE_BIND_POINT_COMPUTE);

    return true;
}

/* Add a barrier to prevent hazards between multiple render passes to the same image. */
static void d3d12_command_list_emit_rt_barrier(struct d3d12_command_list *list, bool colour, bool depth)
{
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    VkMemoryBarrier barrier = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    VkPipelineStageFlags srcStage = 0;
    VkPipelineStageFlags dstStage = 0;

    if (colour)
    {
        srcStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dstStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        barrier.srcAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        barrier.dstAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
    }

    if (depth)
    {
        srcStage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        dstStage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        barrier.srcAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        barrier.dstAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    }

    VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, srcStage, dstStage,
            VK_DEPENDENCY_BY_REGION_BIT, 1, &barrier, 0, NULL, 0, NULL));
    if (colour)
        vkd3d_resource_list_clear(&list->rtv_resources_since_last_barrier);
    if (depth)
        vkd3d_resource_list_clear(&list->dsv_resources_since_last_barrier);
}

static void d3d12_command_list_check_render_pass_hazards(struct d3d12_command_list *list)
{
    struct d3d12_graphics_pipeline_state *graphics = &list->state->u.graphics;
    bool rtv_hazard = false;
    bool dsv_hazard = false;
    unsigned int i;

    for (i = 0; i < graphics->rt_count; ++i)
    {
        if (graphics->null_attachment_mask & (1u << i))
            continue;

        if (!list->rtv_resources[i])
            continue;

        if (vkd3d_resource_list_contains(&list->rtv_resources_since_last_barrier, list->rtv_resources[i]))
        {
            rtv_hazard = true;
            break;
        }
    }

    dsv_hazard = d3d12_command_list_has_depth_stencil_view(list) && list->dsv_resource
            && vkd3d_resource_list_contains(&list->dsv_resources_since_last_barrier, list->dsv_resource);

    if (rtv_hazard || dsv_hazard)
        d3d12_command_list_emit_rt_barrier(list, rtv_hazard, dsv_hazard);

    for (i = 0; i < graphics->rt_count; ++i)
    {
        if (graphics->null_attachment_mask & (1u << i))
            continue;

        if (!list->rtv_resources[i])
            continue;

        vkd3d_resource_list_append(&list->rtv_resources_since_last_barrier, list->rtv_resources[i]);
    }

    if (d3d12_command_list_has_depth_stencil_view(list) && list->dsv_resource && list->dsv_layout_mode != 1)
        vkd3d_resource_list_append(&list->dsv_resources_since_last_barrier, list->dsv_resource);
}

static bool d3d12_command_list_begin_render_pass(struct d3d12_command_list *list)
{
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    struct d3d12_graphics_pipeline_state *graphics;
    struct VkRenderPassBeginInfo begin_desc;
    VkRenderPass vk_render_pass;

    if (!d3d12_command_list_update_graphics_pipeline(list))
        return false;
    if (!d3d12_command_list_update_current_framebuffer(list))
        return false;

    d3d12_command_list_update_descriptors(list, VKD3D_PIPELINE_BIND_POINT_GRAPHICS);

    if (list->current_render_pass != VK_NULL_HANDLE)
        return true;

    d3d12_command_list_check_render_pass_hazards(list);

    vk_render_pass = list->pso_render_pass;
    VKD3D_ASSERT(vk_render_pass);

    begin_desc.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    begin_desc.pNext = NULL;
    begin_desc.renderPass = vk_render_pass;
    begin_desc.framebuffer = list->current_framebuffer;
    begin_desc.renderArea.offset.x = 0;
    begin_desc.renderArea.offset.y = 0;
    d3d12_command_list_get_fb_extent(list,
            &begin_desc.renderArea.extent.width, &begin_desc.renderArea.extent.height, NULL);
    begin_desc.clearValueCount = 0;
    begin_desc.pClearValues = NULL;
    VK_CALL(vkCmdBeginRenderPass(list->vk_command_buffer, &begin_desc, VK_SUBPASS_CONTENTS_INLINE));

    list->current_render_pass = vk_render_pass;

    graphics = &list->state->u.graphics;
    if (graphics->xfb_enabled)
    {
        VK_CALL(vkCmdBeginTransformFeedbackEXT(list->vk_command_buffer, 0, ARRAY_SIZE(list->so_counter_buffers),
                list->so_counter_buffers, list->so_counter_buffer_offsets));

        list->xfb_enabled = true;
    }

    if (graphics->ds_desc.depthBoundsTestEnable && !list->has_depth_bounds)
    {
        list->has_depth_bounds = true;
        VK_CALL(vkCmdSetDepthBounds(list->vk_command_buffer, 0.0f, 1.0f));
    }

    return true;
}

static void d3d12_command_list_check_index_buffer_strip_cut_value(struct d3d12_command_list *list)
{
    struct d3d12_graphics_pipeline_state *graphics = &list->state->u.graphics;

    /* In Vulkan, the strip cut value is derived from the index buffer format. */
    switch (graphics->index_buffer_strip_cut_value)
    {
        case D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF:
            if (list->index_buffer_format != DXGI_FORMAT_R16_UINT)
            {
                FIXME_ONCE("Strip cut value 0xffff is not supported with index buffer format %#x.\n",
                        list->index_buffer_format);
            }
            break;

        case D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF:
            if (list->index_buffer_format != DXGI_FORMAT_R32_UINT)
            {
                FIXME_ONCE("Strip cut value 0xffffffff is not supported with index buffer format %#x.\n",
                        list->index_buffer_format);
            }
            break;

        default:
            break;
    }
}

static void STDMETHODCALLTYPE d3d12_command_list_DrawInstanced(ID3D12GraphicsCommandList6 *iface,
        UINT vertex_count_per_instance, UINT instance_count, UINT start_vertex_location,
        UINT start_instance_location)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    const struct vkd3d_vk_device_procs *vk_procs;

    TRACE("iface %p, vertex_count_per_instance %u, instance_count %u, "
            "start_vertex_location %u, start_instance_location %u.\n",
            iface, vertex_count_per_instance, instance_count,
            start_vertex_location, start_instance_location);

    vk_procs = &list->device->vk_procs;

    if (!d3d12_command_list_begin_render_pass(list))
    {
        WARN("Failed to begin render pass, ignoring draw call.\n");
        return;
    }

    VK_WORK(vkCmdDraw, list->state, vertex_count_per_instance, instance_count, start_vertex_location,
            vertex_count_per_instance,
            instance_count, start_vertex_location, start_instance_location);
}

static void STDMETHODCALLTYPE d3d12_command_list_DrawIndexedInstanced(ID3D12GraphicsCommandList6 *iface,
        UINT index_count_per_instance, UINT instance_count, UINT start_vertex_location,
        INT base_vertex_location, UINT start_instance_location)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    const struct vkd3d_vk_device_procs *vk_procs;

    TRACE("iface %p, index_count_per_instance %u, instance_count %u, start_vertex_location %u, "
            "base_vertex_location %d, start_instance_location %u.\n",
            iface, index_count_per_instance, instance_count, start_vertex_location,
            base_vertex_location, start_instance_location);

    if (!d3d12_command_list_begin_render_pass(list))
    {
        WARN("Failed to begin render pass, ignoring draw call.\n");
        return;
    }

    vk_procs = &list->device->vk_procs;

    d3d12_command_list_check_index_buffer_strip_cut_value(list);

    VK_WORK(vkCmdDrawIndexed, list->state, index_count_per_instance, instance_count, start_vertex_location,
            index_count_per_instance,
            instance_count, start_vertex_location, base_vertex_location, start_instance_location);
}

static void STDMETHODCALLTYPE d3d12_command_list_Dispatch(ID3D12GraphicsCommandList6 *iface,
        UINT x, UINT y, UINT z)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    const struct vkd3d_vk_device_procs *vk_procs;

    TRACE("iface %p, x %u, y %u, z %u.\n", iface, x, y, z);

    if (!d3d12_command_list_update_compute_state(list))
    {
        WARN("Failed to update compute state, ignoring dispatch.\n");
        return;
    }

    vk_procs = &list->device->vk_procs;

    VK_WORK(vkCmdDispatch, list->state, x, y, z, x, y, z);
}

static HRESULT d3d12_command_list_allocate_transfer_buffer(struct d3d12_command_list *list,
        VkDeviceSize size, struct vkd3d_buffer *buffer);

static HRESULT d3d12_command_list_get_transfer_scratch(struct d3d12_command_list *list,
        VkDeviceSize size, VkBuffer *vk_buffer)
{
    struct vkd3d_buffer buffer;
    HRESULT hr;

    if (!list->transfer_scratch || size > list->transfer_scratch_size)
    {
        /* The allocator retains every buffer referenced by this recording,
         * including a previous scratch buffer replaced by a larger one. */
        if (FAILED(hr = d3d12_command_list_allocate_transfer_buffer(list, size, &buffer))) return hr;
        list->transfer_scratch = buffer.vk_buffer;
        list->transfer_scratch_size = buffer.size;
    }
    *vk_buffer = list->transfer_scratch;
    return S_OK;
}

static struct
{
    int enabled;
    LONG64 cpy_buf1_n, cpy_buf1_b;
    LONG64 cpy_alias_n, cpy_alias_b;
    LONG64 cpy_reg_n, cpy_reg_r, cpy_reg_b;
    LONG64 cpy_b2i_n, cpy_i2b_n, cpy_i2i_n, cpy_rows_n, cpy_rows_r;
    LONG64 cpy_incompat_n, cpy_res_i2i_n, cpy_qry_n;
    LONG64 buf1_hist[5], reg_hist[5]; /* <=512, <=4K, <=16K, <=64K, >64K */
    LONG64 fill_n, fill_b;
    LONG64 upd_n, upd_b;
    LONG64 indir_n, indir_c;
    LONG64 sub_n;
    LONG   dumped_29, dumped_up;
} vkd3d_xfer_diag = { -1 };

struct vkd3d_cb_xfer_op { const char *tag; uint64_t a, b, c; };
struct vkd3d_cb_xfer_slot { VkCommandBuffer cb; unsigned int n, total; struct vkd3d_cb_xfer_op ops[24]; };
static struct vkd3d_cb_xfer_slot vkd3d_cb_xfer_tab[4096];

static inline bool vkd3d_xfer_diag_on(void)
{
    if (vkd3d_xfer_diag.enabled < 0)
    {
        const char *e = getenv("VKD3D_DIAG_TRANSFER");
        vkd3d_xfer_diag.enabled = (e && e[0] == '1') ? 1 : 0;
    }
    return vkd3d_xfer_diag.enabled != 0;
}

static inline unsigned int vkd3d_cb_hash(VkCommandBuffer cb)
{
    uintptr_t v = (uintptr_t)cb;
    return (unsigned int)(((v >> 4) ^ (v >> 16)) & 4095u);
}

static inline int vkd3d_sz_bucket(uint64_t sz)
{
    if (sz <= 512) return 0;
    if (sz <= 4096) return 1;
    if (sz <= 16384) return 2;
    if (sz <= 65536) return 3;
    return 4;
}

void vkd3d_xfer_diag_begin_cb(VkCommandBuffer cb)
{
    struct vkd3d_cb_xfer_slot *s;
    if (!vkd3d_xfer_diag_on()) return;
    s = &vkd3d_cb_xfer_tab[vkd3d_cb_hash(cb)];
    s->cb = cb;
    s->n = 0;
    s->total = 0;
}

static void vkd3d_xfer_diag_op(VkCommandBuffer cb, const char *tag, uint64_t a, uint64_t b, uint64_t c)
{
    struct vkd3d_cb_xfer_slot *s;
    if (!vkd3d_xfer_diag_on()) return;
    s = &vkd3d_cb_xfer_tab[vkd3d_cb_hash(cb)];
    if (s->cb != cb) { s->cb = cb; s->n = 0; s->total = 0; }
    s->total++;
    if (s->n < 24) { s->ops[s->n++] = (struct vkd3d_cb_xfer_op){tag, a, b, c}; }
}

static void vkd3d_xfer_diag_tick(unsigned int buf_count, const VkCommandBuffer *bufs)
{
    LONG64 n;
    if (!vkd3d_xfer_diag_on()) return;
    n = __atomic_add_fetch(&vkd3d_xfer_diag.sub_n, 1, __ATOMIC_RELAXED);
    if (n >= 15000 && n <= 15035)
    {
        unsigned int i, j;
        bool any = false;
        for (i = 0; i < buf_count; ++i)
        {
            struct vkd3d_cb_xfer_slot *s = &vkd3d_cb_xfer_tab[vkd3d_cb_hash(bufs[i])];
            if (s->cb == bufs[i] && s->total) { any = true; break; }
        }
        if (any)
        {
            fprintf(stderr, "VKD3D_XFER_FRAME sub=%lld count=%u\n", (long long)n, buf_count);
            for (i = 0; i < buf_count; ++i)
            {
                struct vkd3d_cb_xfer_slot *s = &vkd3d_cb_xfer_tab[vkd3d_cb_hash(bufs[i])];
                if (s->cb == bufs[i] && s->total)
                {
                    fprintf(stderr, "  CB[%2u] total=%u:", i, s->total);
                    for (j = 0; j < s->n && j < 12; ++j)
                        fprintf(stderr, " %s(%llu,%llu,%llu)", s->ops[j].tag,
                                (unsigned long long)s->ops[j].a, (unsigned long long)s->ops[j].b, (unsigned long long)s->ops[j].c);
                    fprintf(stderr, "\n");
                }
            }
        }
    }
    if ((n % 300) == 0)
    {
        LONG64 b1n = __atomic_exchange_n(&vkd3d_xfer_diag.cpy_buf1_n, 0, __ATOMIC_RELAXED);
        LONG64 b1b = __atomic_exchange_n(&vkd3d_xfer_diag.cpy_buf1_b, 0, __ATOMIC_RELAXED);
        LONG64 aln = __atomic_exchange_n(&vkd3d_xfer_diag.cpy_alias_n, 0, __ATOMIC_RELAXED);
        LONG64 alb = __atomic_exchange_n(&vkd3d_xfer_diag.cpy_alias_b, 0, __ATOMIC_RELAXED);
        LONG64 rgn = __atomic_exchange_n(&vkd3d_xfer_diag.cpy_reg_n, 0, __ATOMIC_RELAXED);
        LONG64 rgr = __atomic_exchange_n(&vkd3d_xfer_diag.cpy_reg_r, 0, __ATOMIC_RELAXED);
        LONG64 rgb = __atomic_exchange_n(&vkd3d_xfer_diag.cpy_reg_b, 0, __ATOMIC_RELAXED);
        LONG64 b2i = __atomic_exchange_n(&vkd3d_xfer_diag.cpy_b2i_n, 0, __ATOMIC_RELAXED);
        LONG64 i2b = __atomic_exchange_n(&vkd3d_xfer_diag.cpy_i2b_n, 0, __ATOMIC_RELAXED);
        LONG64 i2i = __atomic_exchange_n(&vkd3d_xfer_diag.cpy_i2i_n, 0, __ATOMIC_RELAXED);
        LONG64 incmp = __atomic_exchange_n(&vkd3d_xfer_diag.cpy_incompat_n, 0, __ATOMIC_RELAXED);
        LONG64 resi = __atomic_exchange_n(&vkd3d_xfer_diag.cpy_res_i2i_n, 0, __ATOMIC_RELAXED);
        LONG64 qryn = __atomic_exchange_n(&vkd3d_xfer_diag.cpy_qry_n, 0, __ATOMIC_RELAXED);
        LONG64 rwn = __atomic_exchange_n(&vkd3d_xfer_diag.cpy_rows_n, 0, __ATOMIC_RELAXED);
        LONG64 rwr = __atomic_exchange_n(&vkd3d_xfer_diag.cpy_rows_r, 0, __ATOMIC_RELAXED);
        LONG64 fln = __atomic_exchange_n(&vkd3d_xfer_diag.fill_n, 0, __ATOMIC_RELAXED);
        LONG64 flb = __atomic_exchange_n(&vkd3d_xfer_diag.fill_b, 0, __ATOMIC_RELAXED);
        LONG64 bh[5], rh[5];
        int k;
        for (k = 0; k < 5; ++k) {
            bh[k] = __atomic_exchange_n(&vkd3d_xfer_diag.buf1_hist[k], 0, __ATOMIC_RELAXED);
            rh[k] = __atomic_exchange_n(&vkd3d_xfer_diag.reg_hist[k], 0, __ATOMIC_RELAXED);
        }
        fprintf(stderr, "VKD3D_XFER sub=%lld buf1=%lld(%.1fM)[%lld,%lld,%lld,%lld,%lld] reg=%lld/%lld(%.1fM)[%lld,%lld,%lld,%lld,%lld] b2i=%lld i2b=%lld i2i=%lld incmp=%lld res_i2i=%lld rows=%lld/%lld qry=%lld fill=%lld(%.1fM)\n",
                (long long)n, (long long)b1n, b1b / 1048576.0,
                (long long)bh[0], (long long)bh[1], (long long)bh[2], (long long)bh[3], (long long)bh[4],
                (long long)rgn, (long long)rgr, rgb / 1048576.0,
                (long long)rh[0], (long long)rh[1], (long long)rh[2], (long long)rh[3], (long long)rh[4],
                (long long)b2i, (long long)i2b, (long long)i2i, (long long)incmp, (long long)resi,
                (long long)rwn, (long long)rwr, (long long)qryn, (long long)fln, flb / 1048576.0);
        (void)aln; (void)alb;
    }
}

static void d3d12_command_list_copy_buffer(struct d3d12_command_list *list,
        struct d3d12_resource *dst, struct d3d12_resource *src, const VkBufferCopy *copy)
{
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;

    if (dst->flags & src->flags & VKD3D_RESOURCE_SPARSE_BUFFER)
    {
        const VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
                VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
        const VkBufferCopy first = {copy->srcOffset, 0, copy->size}, second = {0, copy->dstOffset, copy->size};
        VkBuffer scratch;
        HRESULT hr;

        /* Bindings can change after the list is recorded. Snapshot the source
         * before touching a destination that can share its physical memory. */
        if (FAILED(hr = d3d12_command_list_get_transfer_scratch(list, copy->size, &scratch)))
        {
            d3d12_device_mark_as_removed(list->device, hr, "Failed to stage aliased buffer copy.");
            return;
        }
        VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0, NULL, 0, NULL));
        VK_WORK(vkCmdCopyBuffer, NULL, first.srcOffset, first.dstOffset, first.size,
                src->u.vk_buffer, scratch, 1, &first);
        VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0, NULL, 0, NULL));
        VK_WORK(vkCmdCopyBuffer, NULL, second.srcOffset, second.dstOffset, second.size,
                scratch, dst->u.vk_buffer, 1, &second);
        if (vkd3d_xfer_diag_on()) { __atomic_add_fetch(&vkd3d_xfer_diag.cpy_alias_n, 1, __ATOMIC_RELAXED); __atomic_add_fetch(&vkd3d_xfer_diag.cpy_alias_b, copy->size, __ATOMIC_RELAXED); }
    }
    else
    {
        VK_WORK(vkCmdCopyBuffer, NULL, copy->srcOffset, copy->dstOffset, copy->size,
                src->u.vk_buffer, dst->u.vk_buffer, 1, copy);
        if (vkd3d_xfer_diag_on())
        {
            __atomic_add_fetch(&vkd3d_xfer_diag.cpy_buf1_n, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&vkd3d_xfer_diag.cpy_buf1_b, copy->size, __ATOMIC_RELAXED);
            __atomic_add_fetch(&vkd3d_xfer_diag.buf1_hist[vkd3d_sz_bucket(copy->size)], 1, __ATOMIC_RELAXED);
            vkd3d_xfer_diag_op(list->vk_command_buffer, "B1", copy->size, src->flags, dst->flags);
        }
    }
}

static void STDMETHODCALLTYPE d3d12_command_list_CopyBufferRegion(ID3D12GraphicsCommandList6 *iface,
        ID3D12Resource *dst, UINT64 dst_offset, ID3D12Resource *src, UINT64 src_offset, UINT64 byte_count)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    struct d3d12_resource *dst_resource, *src_resource;
    VkBufferCopy buffer_copy;

    TRACE("iface %p, dst_resource %p, dst_offset %#"PRIx64", src_resource %p, "
            "src_offset %#"PRIx64", byte_count %#"PRIx64".\n",
            iface, dst, dst_offset, src, src_offset, byte_count);

    dst_resource = unsafe_impl_from_ID3D12Resource(dst);
    VKD3D_ASSERT(d3d12_resource_is_buffer(dst_resource));
    src_resource = unsafe_impl_from_ID3D12Resource(src);
    VKD3D_ASSERT(d3d12_resource_is_buffer(src_resource));

    d3d12_command_list_track_resource_usage(list, dst_resource);
    d3d12_command_list_track_resource_usage(list, src_resource);

    d3d12_command_list_end_current_render_pass(list);

    buffer_copy.srcOffset = src_resource->buffer_offset + src_offset;
    buffer_copy.dstOffset = dst_resource->buffer_offset + dst_offset;
    buffer_copy.size = byte_count;

    d3d12_command_list_copy_buffer(list, dst_resource, src_resource, &buffer_copy);
}

static void vk_image_subresource_layers_from_d3d12(VkImageSubresourceLayers *subresource,
        const struct vkd3d_format *format, unsigned int sub_resource_idx, unsigned int miplevel_count)
{
    subresource->aspectMask = format->vk_aspect_mask;
    subresource->mipLevel = sub_resource_idx % miplevel_count;
    subresource->baseArrayLayer = sub_resource_idx / miplevel_count;
    subresource->layerCount = 1;
}

static void vk_extent_3d_from_d3d12_miplevel(VkExtent3D *extent,
        const D3D12_RESOURCE_DESC1 *resource_desc, unsigned int miplevel_idx)
{
    extent->width = d3d12_resource_desc_get_width(resource_desc, miplevel_idx);
    extent->height = d3d12_resource_desc_get_height(resource_desc, miplevel_idx);
    extent->depth = d3d12_resource_desc_get_depth(resource_desc, miplevel_idx);
}

static void vk_buffer_image_copy_from_d3d12(VkBufferImageCopy *copy,
        const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *footprint, unsigned int sub_resource_idx,
        const D3D12_RESOURCE_DESC1 *image_desc, const struct vkd3d_format *format,
        const D3D12_BOX *src_box, unsigned int dst_x, unsigned int dst_y, unsigned int dst_z)
{
    copy->bufferOffset = footprint->Offset;
    if (src_box)
    {
        VkDeviceSize row_count = footprint->Footprint.Height / format->block_height;
        copy->bufferOffset += vkd3d_format_get_data_offset(format, footprint->Footprint.RowPitch,
                row_count * footprint->Footprint.RowPitch, src_box->left, src_box->top, src_box->front);
    }
    copy->bufferRowLength = footprint->Footprint.RowPitch /
            (format->byte_count * format->block_byte_count) * format->block_width;
    copy->bufferImageHeight = footprint->Footprint.Height;
    vk_image_subresource_layers_from_d3d12(&copy->imageSubresource,
            format, sub_resource_idx, image_desc->MipLevels);
    copy->imageOffset.x = dst_x;
    copy->imageOffset.y = dst_y;
    copy->imageOffset.z = dst_z;

    vk_extent_3d_from_d3d12_miplevel(&copy->imageExtent, image_desc,
            copy->imageSubresource.mipLevel);
    copy->imageExtent.width -= copy->imageOffset.x;
    copy->imageExtent.height -= copy->imageOffset.y;
    copy->imageExtent.depth -= copy->imageOffset.z;

    if (src_box)
    {
        copy->imageExtent.width = min(copy->imageExtent.width, src_box->right - src_box->left);
        copy->imageExtent.height = min(copy->imageExtent.height, src_box->bottom - src_box->top);
        copy->imageExtent.depth = min(copy->imageExtent.depth, src_box->back - src_box->front);
    }
    else
    {
        copy->imageExtent.width = min(copy->imageExtent.width, footprint->Footprint.Width);
        copy->imageExtent.height = min(copy->imageExtent.height, footprint->Footprint.Height);
        copy->imageExtent.depth = min(copy->imageExtent.depth, footprint->Footprint.Depth);
    }
}

static void vk_image_buffer_copy_from_d3d12(VkBufferImageCopy *copy,
        const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *footprint, unsigned int sub_resource_idx,
        const D3D12_RESOURCE_DESC1 *image_desc, const struct vkd3d_format *format,
        const D3D12_BOX *src_box, unsigned int dst_x, unsigned int dst_y, unsigned int dst_z)
{
    VkDeviceSize row_count = footprint->Footprint.Height / format->block_height;

    copy->bufferOffset = footprint->Offset + vkd3d_format_get_data_offset(format,
            footprint->Footprint.RowPitch, row_count * footprint->Footprint.RowPitch, dst_x, dst_y, dst_z);
    copy->bufferRowLength = footprint->Footprint.RowPitch /
            (format->byte_count * format->block_byte_count) * format->block_width;
    copy->bufferImageHeight = footprint->Footprint.Height;
    vk_image_subresource_layers_from_d3d12(&copy->imageSubresource,
            format, sub_resource_idx, image_desc->MipLevels);
    copy->imageOffset.x = src_box ? src_box->left : 0;
    copy->imageOffset.y = src_box ? src_box->top : 0;
    copy->imageOffset.z = src_box ? src_box->front : 0;
    if (src_box)
    {
        copy->imageExtent.width = src_box->right - src_box->left;
        copy->imageExtent.height = src_box->bottom - src_box->top;
        copy->imageExtent.depth = src_box->back - src_box->front;
    }
    else
    {
        unsigned int miplevel = copy->imageSubresource.mipLevel;
        vk_extent_3d_from_d3d12_miplevel(&copy->imageExtent, image_desc, miplevel);
    }
}

static void vk_image_copy_from_d3d12(VkImageCopy *image_copy,
        unsigned int src_sub_resource_idx, unsigned int dst_sub_resource_idx,
        const D3D12_RESOURCE_DESC1 *src_desc, const D3D12_RESOURCE_DESC1 *dst_desc,
        const struct vkd3d_format *src_format, const struct vkd3d_format *dst_format,
        const D3D12_BOX *src_box, unsigned int dst_x, unsigned int dst_y, unsigned int dst_z)
{
    vk_image_subresource_layers_from_d3d12(&image_copy->srcSubresource,
            src_format, src_sub_resource_idx, src_desc->MipLevels);
    image_copy->srcOffset.x = src_box ? src_box->left : 0;
    image_copy->srcOffset.y = src_box ? src_box->top : 0;
    image_copy->srcOffset.z = src_box ? src_box->front : 0;
    vk_image_subresource_layers_from_d3d12(&image_copy->dstSubresource,
            dst_format, dst_sub_resource_idx, dst_desc->MipLevels);
    image_copy->dstOffset.x = dst_x;
    image_copy->dstOffset.y = dst_y;
    image_copy->dstOffset.z = dst_z;
    if (src_box)
    {
        image_copy->extent.width = src_box->right - src_box->left;
        image_copy->extent.height = src_box->bottom - src_box->top;
        image_copy->extent.depth = src_box->back - src_box->front;
    }
    else
    {
        unsigned int miplevel = image_copy->srcSubresource.mipLevel;
        vk_extent_3d_from_d3d12_miplevel(&image_copy->extent, src_desc, miplevel);
    }
}

static HRESULT d3d12_command_list_allocate_transfer_buffer(struct d3d12_command_list *list,
        VkDeviceSize size, struct vkd3d_buffer *buffer)
{
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    struct d3d12_device *device = list->device;
    D3D12_HEAP_PROPERTIES heap_properties;
    D3D12_RESOURCE_DESC1 buffer_desc;
    size_t i;
    HRESULT hr;

    /* Sizes round up to powers of two from 64 KiB, so that buffers of reset allocators can be reused instead of
     * allocating device memory for every incompatible copy. */
    size = max(size, 65536);
    if (size & (size - 1))
    {
        VkDeviceSize pow2 = 65536;
        while (pow2 < size) pow2 <<= 1;
        size = pow2;
    }
    vkd3d_mutex_lock(&device->transfer_pool_mutex);
    for (i = 0; i < device->transfer_pool_count; ++i)
    {
        if (device->transfer_pool[i].size != size)
            continue;
        *buffer = device->transfer_pool[i];
        device->transfer_pool[i] = device->transfer_pool[--device->transfer_pool_count];
        device->transfer_pool_bytes -= size;
        vkd3d_mutex_unlock(&device->transfer_pool_mutex);
        if (!d3d12_command_allocator_add_transfer_buffer(list->allocator, buffer))
        {
            ERR("Failed to add transfer buffer.\n");
            vkd3d_buffer_destroy(buffer, device);
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }
    vkd3d_mutex_unlock(&device->transfer_pool_mutex);

    memset(&heap_properties, 0, sizeof(heap_properties));
    heap_properties.Type = D3D12_HEAP_TYPE_DEFAULT;

    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Alignment = 0;
    buffer_desc.Width = size;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.Format = DXGI_FORMAT_UNKNOWN;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.SampleDesc.Quality = 0;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    buffer_desc.Flags = D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;

    if (FAILED(hr = vkd3d_create_buffer(device, &heap_properties, D3D12_HEAP_FLAG_NONE,
            &buffer_desc, &buffer->vk_buffer)))
        return hr;
    if (FAILED(hr = vkd3d_allocate_buffer_memory(device, buffer->vk_buffer,
            &heap_properties, D3D12_HEAP_FLAG_NONE, &buffer->vk_memory, NULL, NULL)))
    {
        VK_CALL(vkDestroyBuffer(device->vk_device, buffer->vk_buffer, NULL));
        return hr;
    }
    buffer->size = size;

    if (!d3d12_command_allocator_add_transfer_buffer(list->allocator, buffer))
    {
        ERR("Failed to add transfer buffer.\n");
        vkd3d_buffer_destroy(buffer, device);
        return E_OUTOFMEMORY;
    }

    return S_OK;
}

static unsigned int vk_image_subresource_layers_for_plane_copy(VkImageSubresourceLayers *subresource,
        const struct vkd3d_format *format, unsigned int sub_resource_idx,
        const D3D12_RESOURCE_DESC1 *desc)
{
    const VkImageAspectFlags ds_mask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    unsigned int mips = desc->MipLevels ? desc->MipLevels : 1;

    if ((format->vk_aspect_mask & ds_mask) == ds_mask)
    {
        unsigned int layers = d3d12_resource_desc_get_layer_count(desc);
        unsigned int plane_stride = mips * (layers ? layers : 1);
        unsigned int plane = plane_stride ? (sub_resource_idx / plane_stride) : 0;
        unsigned int local_idx = plane_stride ? (sub_resource_idx % plane_stride) : sub_resource_idx;

        subresource->mipLevel = local_idx % mips;
        subresource->baseArrayLayer = local_idx / mips;
        subresource->layerCount = 1;
        if (plane == 0)
        {
            subresource->aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            return (format->vk_format == VK_FORMAT_D16_UNORM_S8_UINT) ? 2u : 4u;
        }
        else
        {
            subresource->aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
            return 1u;
        }
    }

    vk_image_subresource_layers_from_d3d12(subresource, format, sub_resource_idx, mips);
    return format->byte_count;
}

static bool d3d12_image_bindings_disjoint(const struct d3d12_resource *src, const struct d3d12_resource *dst)
{
    return src->heap && dst->heap && (src->heap != dst->heap || (src->heap_offset <= dst->heap_offset
            ? dst->heap_offset - src->heap_offset >= src->heap_size
            : src->heap_offset - dst->heap_offset >= dst->heap_size));
}

static bool d3d12_command_list_can_copy_depth_stencil_plane(const struct d3d12_command_list *list,
        const struct d3d12_resource *src, VkImageAspectFlags src_aspect,
        const struct d3d12_resource *dst, VkImageAspectFlags dst_aspect)
{
    VkImageAspectFlags plane;
    VkFormat color, depth_stencil;

    if (!list->device->vk_info.KHR_maintenance8 || !(list->vk_queue_flags & VK_QUEUE_GRAPHICS_BIT)
            || src->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
            || dst->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
            || src->desc.SampleDesc.Count != 1 || dst->desc.SampleDesc.Count != 1
            || !d3d12_image_bindings_disjoint(src, dst))
        return false;

    if (dst_aspect == VK_IMAGE_ASPECT_COLOR_BIT)
    {
        color = dst->format->vk_format;
        depth_stencil = src->format->vk_format;
        plane = src_aspect;
    }
    else if (src_aspect == VK_IMAGE_ASPECT_COLOR_BIT)
    {
        color = src->format->vk_format;
        depth_stencil = dst->format->vk_format;
        plane = dst_aspect;
    }
    else
        return false;

    if (plane == VK_IMAGE_ASPECT_STENCIL_BIT)
        return (depth_stencil == VK_FORMAT_S8_UINT || depth_stencil == VK_FORMAT_D16_UNORM_S8_UINT
                || depth_stencil == VK_FORMAT_D24_UNORM_S8_UINT || depth_stencil == VK_FORMAT_D32_SFLOAT_S8_UINT)
                && (color == VK_FORMAT_R8_UNORM || color == VK_FORMAT_R8_SNORM
                || color == VK_FORMAT_R8_UINT || color == VK_FORMAT_R8_SINT);
    return plane == VK_IMAGE_ASPECT_DEPTH_BIT
            && (depth_stencil == VK_FORMAT_D16_UNORM || depth_stencil == VK_FORMAT_D16_UNORM_S8_UINT)
            && (color == VK_FORMAT_R16_UNORM || color == VK_FORMAT_R16_SNORM || color == VK_FORMAT_R16_SFLOAT
            || color == VK_FORMAT_R16_UINT || color == VK_FORMAT_R16_SINT);
}

/* Fullscreen triangle VS (gl_VertexIndex -> NDC triangle) + depth texelFetch FS (gl_FragDepth).
 * Compiled with glslangValidator -V and validated with spirv-val. */
static const uint32_t vkd3d_vs_depth_copy_spv[280] = {
    0x07230203u, 0x00010000u, 0x0008000bu, 0x0000002au, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
    0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
    0x0007000fu, 0x00000000u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x0000000cu, 0x00000021u, 0x00030003u,
    0x00000002u, 0x000001c2u, 0x00040005u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00030005u, 0x00000009u,
    0x00000070u, 0x00060005u, 0x0000000cu, 0x565f6c67u, 0x65747265u, 0x646e4978u, 0x00007865u, 0x00060005u,
    0x0000001fu, 0x505f6c67u, 0x65567265u, 0x78657472u, 0x00000000u, 0x00060006u, 0x0000001fu, 0x00000000u,
    0x505f6c67u, 0x7469736fu, 0x006e6f69u, 0x00070006u, 0x0000001fu, 0x00000001u, 0x505f6c67u, 0x746e696fu,
    0x657a6953u, 0x00000000u, 0x00070006u, 0x0000001fu, 0x00000002u, 0x435f6c67u, 0x4470696cu, 0x61747369u,
    0x0065636eu, 0x00070006u, 0x0000001fu, 0x00000003u, 0x435f6c67u, 0x446c6c75u, 0x61747369u, 0x0065636eu,
    0x00030005u, 0x00000021u, 0x00000000u, 0x00040047u, 0x0000000cu, 0x0000000bu, 0x0000002au, 0x00030047u,
    0x0000001fu, 0x00000002u, 0x00050048u, 0x0000001fu, 0x00000000u, 0x0000000bu, 0x00000000u, 0x00050048u,
    0x0000001fu, 0x00000001u, 0x0000000bu, 0x00000001u, 0x00050048u, 0x0000001fu, 0x00000002u, 0x0000000bu,
    0x00000003u, 0x00050048u, 0x0000001fu, 0x00000003u, 0x0000000bu, 0x00000004u, 0x00020013u, 0x00000002u,
    0x00030021u, 0x00000003u, 0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u,
    0x00000006u, 0x00000002u, 0x00040020u, 0x00000008u, 0x00000007u, 0x00000007u, 0x00040015u, 0x0000000au,
    0x00000020u, 0x00000001u, 0x00040020u, 0x0000000bu, 0x00000001u, 0x0000000au, 0x0004003bu, 0x0000000bu,
    0x0000000cu, 0x00000001u, 0x0004002bu, 0x0000000au, 0x0000000eu, 0x00000001u, 0x0004002bu, 0x0000000au,
    0x00000010u, 0x00000002u, 0x0004002bu, 0x00000006u, 0x00000018u, 0x3f800000u, 0x00040017u, 0x0000001bu,
    0x00000006u, 0x00000004u, 0x00040015u, 0x0000001cu, 0x00000020u, 0x00000000u, 0x0004002bu, 0x0000001cu,
    0x0000001du, 0x00000001u, 0x0004001cu, 0x0000001eu, 0x00000006u, 0x0000001du, 0x0006001eu, 0x0000001fu,
    0x0000001bu, 0x00000006u, 0x0000001eu, 0x0000001eu, 0x00040020u, 0x00000020u, 0x00000003u, 0x0000001fu,
    0x0004003bu, 0x00000020u, 0x00000021u, 0x00000003u, 0x0004002bu, 0x0000000au, 0x00000022u, 0x00000000u,
    0x0004002bu, 0x00000006u, 0x00000024u, 0x00000000u, 0x00040020u, 0x00000028u, 0x00000003u, 0x0000001bu,
    0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200f8u, 0x00000005u, 0x0004003bu,
    0x00000008u, 0x00000009u, 0x00000007u, 0x0004003du, 0x0000000au, 0x0000000du, 0x0000000cu, 0x000500c7u,
    0x0000000au, 0x0000000fu, 0x0000000du, 0x0000000eu, 0x000500c4u, 0x0000000au, 0x00000011u, 0x0000000fu,
    0x00000010u, 0x0004006fu, 0x00000006u, 0x00000012u, 0x00000011u, 0x0004003du, 0x0000000au, 0x00000013u,
    0x0000000cu, 0x000500c7u, 0x0000000au, 0x00000014u, 0x00000013u, 0x00000010u, 0x000500c4u, 0x0000000au,
    0x00000015u, 0x00000014u, 0x0000000eu, 0x0004006fu, 0x00000006u, 0x00000016u, 0x00000015u, 0x00050050u,
    0x00000007u, 0x00000017u, 0x00000012u, 0x00000016u, 0x00050050u, 0x00000007u, 0x00000019u, 0x00000018u,
    0x00000018u, 0x00050083u, 0x00000007u, 0x0000001au, 0x00000017u, 0x00000019u, 0x0003003eu, 0x00000009u,
    0x0000001au, 0x0004003du, 0x00000007u, 0x00000023u, 0x00000009u, 0x00050051u, 0x00000006u, 0x00000025u,
    0x00000023u, 0x00000000u, 0x00050051u, 0x00000006u, 0x00000026u, 0x00000023u, 0x00000001u, 0x00070050u,
    0x0000001bu, 0x00000027u, 0x00000025u, 0x00000026u, 0x00000024u, 0x00000018u, 0x00050041u, 0x00000028u,
    0x00000029u, 0x00000021u, 0x00000022u, 0x0003003eu, 0x00000029u, 0x00000027u, 0x000100fdu, 0x00010038u,
};

static const uint32_t vkd3d_fs_depth_copy_spv[192] = {
    0x07230203u, 0x00010000u, 0x0008000bu, 0x0000001bu, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
    0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
    0x0007000fu, 0x00000004u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00000008u, 0x0000000fu, 0x00030010u,
    0x00000004u, 0x00000007u, 0x00030010u, 0x00000004u, 0x0000000cu, 0x00030003u, 0x00000002u, 0x000001c2u,
    0x000b0004u, 0x455f4c47u, 0x735f5458u, 0x6c706d61u, 0x656c7265u, 0x745f7373u, 0x75747865u, 0x665f6572u,
    0x74636e75u, 0x736e6f69u, 0x00000000u, 0x00040005u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00060005u,
    0x00000008u, 0x465f6c67u, 0x44676172u, 0x68747065u, 0x00000000u, 0x00050005u, 0x0000000bu, 0x5f637273u,
    0x74706564u, 0x00000068u, 0x00060005u, 0x0000000fu, 0x465f6c67u, 0x43676172u, 0x64726f6fu, 0x00000000u,
    0x00040047u, 0x00000008u, 0x0000000bu, 0x00000016u, 0x00040047u, 0x0000000bu, 0x00000021u, 0x00000000u,
    0x00040047u, 0x0000000bu, 0x00000022u, 0x00000000u, 0x00040047u, 0x0000000fu, 0x0000000bu, 0x0000000fu,
    0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u,
    0x00040020u, 0x00000007u, 0x00000003u, 0x00000006u, 0x0004003bu, 0x00000007u, 0x00000008u, 0x00000003u,
    0x00090019u, 0x00000009u, 0x00000006u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u,
    0x00000000u, 0x00040020u, 0x0000000au, 0x00000000u, 0x00000009u, 0x0004003bu, 0x0000000au, 0x0000000bu,
    0x00000000u, 0x00040017u, 0x0000000du, 0x00000006u, 0x00000004u, 0x00040020u, 0x0000000eu, 0x00000001u,
    0x0000000du, 0x0004003bu, 0x0000000eu, 0x0000000fu, 0x00000001u, 0x00040017u, 0x00000010u, 0x00000006u,
    0x00000002u, 0x00040015u, 0x00000013u, 0x00000020u, 0x00000001u, 0x00040017u, 0x00000014u, 0x00000013u,
    0x00000002u, 0x0004002bu, 0x00000013u, 0x00000016u, 0x00000000u, 0x00040015u, 0x00000018u, 0x00000020u,
    0x00000000u, 0x0004002bu, 0x00000018u, 0x00000019u, 0x00000000u, 0x00050036u, 0x00000002u, 0x00000004u,
    0x00000000u, 0x00000003u, 0x000200f8u, 0x00000005u, 0x0004003du, 0x00000009u, 0x0000000cu, 0x0000000bu,
    0x0004003du, 0x0000000du, 0x00000011u, 0x0000000fu, 0x0007004fu, 0x00000010u, 0x00000012u, 0x00000011u,
    0x00000011u, 0x00000000u, 0x00000001u, 0x0004006eu, 0x00000014u, 0x00000015u, 0x00000012u, 0x0007005fu,
    0x0000000du, 0x00000017u, 0x0000000cu, 0x00000015u, 0x00000002u, 0x00000016u, 0x00050051u, 0x00000006u,
    0x0000001au, 0x00000017u, 0x00000000u, 0x0003003eu, 0x00000008u, 0x0000001au, 0x000100fdu, 0x00010038u,
};

static bool d3d12_device_ensure_depth_copy_meta(struct d3d12_device *device)
{
    static const VkFormat formats[2] = { VK_FORMAT_D32_SFLOAT, VK_FORMAT_D32_SFLOAT_S8_UINT };
    static const VkDynamicState dyn_states[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkShaderModule vs_mod = VK_NULL_HANDLE, fs_mod = VK_NULL_HANDLE;
    VkDescriptorSetLayoutBinding binding = { 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo set_info = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkPipelineLayoutCreateInfo pl_info = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkShaderModuleCreateInfo sm_info = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkPipelineShaderStageCreateInfo stages[2];
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineDynamicStateCreateInfo dyn = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkGraphicsPipelineCreateInfo gp = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    unsigned int i;
    bool ok = false;

    if (__atomic_load_n(&device->depth_copy_meta.initialized, __ATOMIC_ACQUIRE))
        return !device->depth_copy_meta.failed;

    vkd3d_mutex_lock(&device->depth_copy_meta.mutex);
    if (device->depth_copy_meta.initialized)
    {
        ok = !device->depth_copy_meta.failed;
        vkd3d_mutex_unlock(&device->depth_copy_meta.mutex);
        return ok;
    }

    set_info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    set_info.bindingCount = 1;
    set_info.pBindings = &binding;
    if (VK_CALL(vkCreateDescriptorSetLayout(device->vk_device, &set_info, NULL, &device->depth_copy_meta.set_layout)) < 0)
        goto fail;

    pl_info.setLayoutCount = 1;
    pl_info.pSetLayouts = &device->depth_copy_meta.set_layout;
    if (VK_CALL(vkCreatePipelineLayout(device->vk_device, &pl_info, NULL, &device->depth_copy_meta.pipeline_layout)) < 0)
        goto fail;

    sm_info.codeSize = sizeof(vkd3d_vs_depth_copy_spv);
    sm_info.pCode = vkd3d_vs_depth_copy_spv;
    if (VK_CALL(vkCreateShaderModule(device->vk_device, &sm_info, NULL, &vs_mod)) < 0)
        goto fail;

    sm_info.codeSize = sizeof(vkd3d_fs_depth_copy_spv);
    sm_info.pCode = vkd3d_fs_depth_copy_spv;
    if (VK_CALL(vkCreateShaderModule(device->vk_device, &sm_info, NULL, &fs_mod)) < 0)
        goto fail;

    memset(stages, 0, sizeof(stages));
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs_mod;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs_mod;
    stages[1].pName = "main";

    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rs.lineWidth = 1.0f;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    ds.depthTestEnable = VK_TRUE;
    ds.depthWriteEnable = VK_TRUE;
    ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    ds.stencilTestEnable = VK_FALSE;
    dyn.dynamicStateCount = ARRAY_SIZE(dyn_states);
    dyn.pDynamicStates = dyn_states;

    gp.stageCount = 2;
    gp.pStages = stages;
    gp.pVertexInputState = &vi;
    gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vp;
    gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ms;
    gp.pDepthStencilState = &ds;
    gp.pColorBlendState = &cb;
    gp.pDynamicState = &dyn;
    gp.layout = device->depth_copy_meta.pipeline_layout;

    /* [0]: D32_SFLOAT depth copy, [1]: D32_SFLOAT_S8_UINT depth copy */
    for (i = 0; i < 2; ++i)
    {
        VkAttachmentDescription att = {0};
        VkAttachmentReference ds_ref = { 0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
        VkSubpassDescription subpass = {0};
        VkRenderPassCreateInfo rp_info = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };

        att.format = formats[i];
        att.samples = VK_SAMPLE_COUNT_1_BIT;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.stencilLoadOp = (i == 1) ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att.stencilStoreOp = (i == 1) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        att.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.pDepthStencilAttachment = &ds_ref;

        rp_info.attachmentCount = 1;
        rp_info.pAttachments = &att;
        rp_info.subpassCount = 1;
        rp_info.pSubpasses = &subpass;

        if (VK_CALL(vkCreateRenderPass(device->vk_device, &rp_info, NULL, &device->depth_copy_meta.render_pass[i])) < 0)
            goto fail;
        gp.renderPass = device->depth_copy_meta.render_pass[i];
        if (VK_CALL(vkCreateGraphicsPipelines(device->vk_device, device->vk_pipeline_cache, 1, &gp, NULL,
                &device->depth_copy_meta.pipeline[i])) < 0)
            goto fail;
    }

    ok = true;
fail:
    if (fs_mod) VK_CALL(vkDestroyShaderModule(device->vk_device, fs_mod, NULL));
    if (vs_mod) VK_CALL(vkDestroyShaderModule(device->vk_device, vs_mod, NULL));
    device->depth_copy_meta.failed = !ok;
    __atomic_store_n(&device->depth_copy_meta.initialized, true, __ATOMIC_RELEASE);
    vkd3d_mutex_unlock(&device->depth_copy_meta.mutex);
    return ok;
}

static bool d3d12_command_list_copy_depth_plane_meta(struct d3d12_command_list *list,
        struct d3d12_resource *dst_resource, const VkImageSubresourceLayers *dst_sub,
        const struct vkd3d_format *dst_format, unsigned int dst_x, unsigned int dst_y,
        struct d3d12_resource *src_resource, const VkImageSubresourceLayers *src_sub,
        const struct vkd3d_format *src_format, unsigned int src_x, unsigned int src_y,
        const VkExtent3D *extent)
{
    static int depth_enabled = -1;
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    struct d3d12_device *device = list->device;
    VkImageViewCreateInfo view_info = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkFramebufferCreateInfo fb_info = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    VkRenderPassBeginInfo rp_begin = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    VkImageMemoryBarrier barriers[2];
    VkDescriptorImageInfo desc_img = {0};
    VkWriteDescriptorSet write = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    VkViewport vp;
    VkRect2D sc;
    VkExtent3D dst_mip_ext;
    VkImageView src_view = VK_NULL_HANDLE, dst_view = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    int idx;

    if (depth_enabled < 0)
    {
        const char *e = getenv("VKD3D_DEPTH_COPY_META");
        depth_enabled = (!e || strcmp(e, "0")) ? 1 : 0;
    }
    if (!depth_enabled || !device->vk_info.KHR_push_descriptor || !(list->vk_queue_flags & VK_QUEUE_GRAPHICS_BIT)
            || src_x != dst_x || src_y != dst_y
            || src_sub->aspectMask != VK_IMAGE_ASPECT_DEPTH_BIT
            || dst_sub->aspectMask != VK_IMAGE_ASPECT_DEPTH_BIT
            || (src_format->vk_format != VK_FORMAT_D32_SFLOAT && src_format->vk_format != VK_FORMAT_D32_SFLOAT_S8_UINT)
            || (dst_format->vk_format != VK_FORMAT_D32_SFLOAT && dst_format->vk_format != VK_FORMAT_D32_SFLOAT_S8_UINT)
            || src_resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
            || dst_resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
            || src_resource->desc.SampleDesc.Count != 1 || dst_resource->desc.SampleDesc.Count != 1
            || src_resource->desc.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN
            || dst_resource->desc.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN
            || (src_resource->desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)
            || !d3d12_image_bindings_disjoint(src_resource, dst_resource))
        return false;

    idx = (dst_format->vk_format == VK_FORMAT_D32_SFLOAT_S8_UINT) ? 1 : 0;
    if (!d3d12_device_ensure_depth_copy_meta(device) || !device->depth_copy_meta.pipeline[idx])
        return false;

    vk_extent_3d_from_d3d12_miplevel(&dst_mip_ext, &dst_resource->desc, dst_sub->mipLevel);

    view_info.image = src_resource->u.vk_image;
    view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_info.format = src_format->vk_format;
    view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    view_info.subresourceRange.baseMipLevel = src_sub->mipLevel;
    view_info.subresourceRange.levelCount = 1;
    view_info.subresourceRange.baseArrayLayer = src_sub->baseArrayLayer;
    view_info.subresourceRange.layerCount = 1;
    if (VK_CALL(vkCreateImageView(device->vk_device, &view_info, NULL, &src_view)) < 0)
        return false;
    if (!d3d12_command_allocator_add_raw_image_view(list->allocator, src_view))
    {
        VK_CALL(vkDestroyImageView(device->vk_device, src_view, NULL));
        return false;
    }

    view_info.image = dst_resource->u.vk_image;
    view_info.format = dst_format->vk_format;
    view_info.subresourceRange.aspectMask = dst_format->vk_aspect_mask;
    view_info.subresourceRange.baseMipLevel = dst_sub->mipLevel;
    view_info.subresourceRange.baseArrayLayer = dst_sub->baseArrayLayer;
    if (VK_CALL(vkCreateImageView(device->vk_device, &view_info, NULL, &dst_view)) < 0)
        return false;
    if (!d3d12_command_allocator_add_raw_image_view(list->allocator, dst_view))
    {
        VK_CALL(vkDestroyImageView(device->vk_device, dst_view, NULL));
        return false;
    }

    fb_info.renderPass = device->depth_copy_meta.render_pass[idx];
    fb_info.attachmentCount = 1;
    fb_info.pAttachments = &dst_view;
    fb_info.width = dst_mip_ext.width;
    fb_info.height = dst_mip_ext.height;
    fb_info.layers = 1;
    if (VK_CALL(vkCreateFramebuffer(device->vk_device, &fb_info, NULL, &fb)) < 0)
        return false;
    if (!d3d12_command_allocator_add_framebuffer(list->allocator, fb))
    {
        VK_CALL(vkDestroyFramebuffer(device->vk_device, fb, NULL));
        return false;
    }

    memset(barriers, 0, sizeof(barriers));
    barriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barriers[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barriers[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barriers[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[0].image = src_resource->u.vk_image;
    barriers[0].subresourceRange = (VkImageSubresourceRange){ src_format->vk_aspect_mask,
            src_sub->mipLevel, 1, src_sub->baseArrayLayer, 1 };

    barriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barriers[1].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    barriers[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barriers[1].newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    barriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[1].image = dst_resource->u.vk_image;
    barriers[1].subresourceRange = (VkImageSubresourceRange){ dst_format->vk_aspect_mask,
            dst_sub->mipLevel, 1, dst_sub->baseArrayLayer, 1 };

    VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
                | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
            0, 0, NULL, 0, NULL, 2, barriers));

    rp_begin.renderPass = device->depth_copy_meta.render_pass[idx];
    rp_begin.framebuffer = fb;
    rp_begin.renderArea.offset.x = dst_x;
    rp_begin.renderArea.offset.y = dst_y;
    rp_begin.renderArea.extent.width = extent->width;
    rp_begin.renderArea.extent.height = extent->height;
    VK_CALL(vkCmdBeginRenderPass(list->vk_command_buffer, &rp_begin, VK_SUBPASS_CONTENTS_INLINE));

    VK_CALL(vkCmdBindPipeline(list->vk_command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
            device->depth_copy_meta.pipeline[idx]));

    vp = (VkViewport){ 0.0f, 0.0f, (float)dst_mip_ext.width, (float)dst_mip_ext.height, 0.0f, 1.0f };
    sc = (VkRect2D){ { (int32_t)dst_x, (int32_t)dst_y }, { extent->width, extent->height } };
    VK_CALL(vkCmdSetViewport(list->vk_command_buffer, 0, 1, &vp));
    VK_CALL(vkCmdSetScissor(list->vk_command_buffer, 0, 1, &sc));

    desc_img.imageView = src_view;
    desc_img.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    write.pImageInfo = &desc_img;
    VK_CALL(vkCmdPushDescriptorSetKHR(list->vk_command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
            device->depth_copy_meta.pipeline_layout, 0, 1, &write));

    VK_WORK(vkCmdDraw, NULL, 3, 1, 0, 3, 1, 0, 0);
    VK_CALL(vkCmdEndRenderPass(list->vk_command_buffer));

    barriers[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barriers[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barriers[0].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

    barriers[1].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barriers[1].oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    barriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

    VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
                | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, NULL, 0, NULL, 2, barriers));

    list->bound_pipelines[VKD3D_PIPELINE_BIND_POINT_GRAPHICS] = VK_NULL_HANDLE;
    d3d12_command_list_invalidate_root_parameters(list, VKD3D_PIPELINE_BIND_POINT_GRAPHICS);
    if (list->has_cached_viewports)
        VK_CALL(vkCmdSetViewport(list->vk_command_buffer, 0, ARRAY_SIZE(list->cached_viewports), list->cached_viewports));
    if (list->has_cached_scissors)
        VK_CALL(vkCmdSetScissor(list->vk_command_buffer, 0, ARRAY_SIZE(list->cached_scissors), list->cached_scissors));

    if (vkd3d_xfer_diag_on())
        vkd3d_xfer_diag_op(list->vk_command_buffer, "META_D32", extent->width, extent->height, idx);
    return true;
}

static void d3d12_command_list_copy_incompatible_texture_region(struct d3d12_command_list *list,
        struct d3d12_resource *dst_resource, unsigned int dst_sub_resource_idx,
        const struct vkd3d_format *dst_format, unsigned int dst_x, unsigned int dst_y, unsigned int dst_z,
        struct d3d12_resource *src_resource, unsigned int src_sub_resource_idx,
        const struct vkd3d_format *src_format, const D3D12_BOX *src_box, unsigned int layer_count)
{
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    const D3D12_RESOURCE_DESC1 *dst_desc = &dst_resource->desc;
    const D3D12_RESOURCE_DESC1 *src_desc = &src_resource->desc;
    const VkDeviceSize scratch_budget = 4u << 20;
    VkImageSubresourceLayers src_sub, dst_sub;
    unsigned int src_plane_bytes, dst_plane_bytes;
    VkBuffer transfer_buffer;
    VkBufferImageCopy buffer_image_copy, src_copy, dst_copy;
    VkBufferMemoryBarrier vk_barrier;
    unsigned int rows, rows_per_copy, row;
    VkDeviceSize row_size;
    HRESULT hr;

    TRACE("Copying incompatible texture formats %#x, %#x -> %#x, %#x.\n",
            src_format->dxgi_format, src_format->vk_format,
            dst_format->dxgi_format, dst_format->vk_format);

    VKD3D_ASSERT(d3d12_resource_is_texture(dst_resource));
    VKD3D_ASSERT(d3d12_resource_is_texture(src_resource));
    VKD3D_ASSERT(!vkd3d_format_is_compressed(dst_format));
    VKD3D_ASSERT(!vkd3d_format_is_compressed(src_format));

    src_plane_bytes = vk_image_subresource_layers_for_plane_copy(&src_sub,
            src_format, src_sub_resource_idx, src_desc);
    dst_plane_bytes = vk_image_subresource_layers_for_plane_copy(&dst_sub,
            dst_format, dst_sub_resource_idx, dst_desc);
    if (src_plane_bytes != dst_plane_bytes || !src_plane_bytes)
    {
        WARN("Incompatible plane byte counts %u -> %u (%#x sub %u -> %#x sub %u), skipping copy.\n",
                src_plane_bytes, dst_plane_bytes,
                src_format->dxgi_format, src_sub_resource_idx,
                dst_format->dxgi_format, dst_sub_resource_idx);
        return;
    }

    buffer_image_copy.bufferOffset = 0;
    buffer_image_copy.bufferRowLength = 0;
    buffer_image_copy.bufferImageHeight = 0;
    buffer_image_copy.imageSubresource = src_sub;
    buffer_image_copy.imageSubresource.layerCount = layer_count;
    if (src_box)
    {
        buffer_image_copy.imageOffset.x = src_box->left;
        buffer_image_copy.imageOffset.y = src_box->top;
        buffer_image_copy.imageOffset.z = src_box->front;
        buffer_image_copy.imageExtent.width = src_box->right - src_box->left;
        buffer_image_copy.imageExtent.height = src_box->bottom - src_box->top;
        buffer_image_copy.imageExtent.depth = src_box->back - src_box->front;
    }
    else
    {
        buffer_image_copy.imageOffset.x = 0;
        buffer_image_copy.imageOffset.y = 0;
        buffer_image_copy.imageOffset.z = 0;
        vk_extent_3d_from_d3d12_miplevel(&buffer_image_copy.imageExtent, src_desc, src_sub.mipLevel);
    }

    if (layer_count == 1 && d3d12_command_list_copy_depth_plane_meta(list,
            dst_resource, &dst_sub, dst_format, dst_x, dst_y,
            src_resource, &src_sub, src_format,
            buffer_image_copy.imageOffset.x, buffer_image_copy.imageOffset.y,
            &buffer_image_copy.imageExtent))
        return;

    if (d3d12_command_list_can_copy_depth_stencil_plane(list, src_resource, src_sub.aspectMask,
            dst_resource, dst_sub.aspectMask))
    {
        VkImageCopy copy = {.srcSubresource = src_sub, .dstSubresource = dst_sub,
                .srcOffset = buffer_image_copy.imageOffset, .dstOffset = {dst_x, dst_y, dst_z},
                .extent = buffer_image_copy.imageExtent};

        copy.srcSubresource.layerCount = copy.dstSubresource.layerCount = layer_count;
        VK_WORK(vkCmdCopyImage, NULL, 1, 0, 0,
                src_resource->u.vk_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                dst_resource->u.vk_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        if (vkd3d_xfer_diag_on())
        {
            __atomic_add_fetch(&vkd3d_xfer_diag.cpy_incompat_n, 1, __ATOMIC_RELAXED);
            vkd3d_xfer_diag_op(list->vk_command_buffer, "DS_IMG",
                    ((uint64_t)copy.extent.width << 16) | copy.extent.height,
                    ((uint64_t)src_format->vk_format << 8) | src_sub.aspectMask,
                    ((uint64_t)dst_format->vk_format << 8) | dst_sub.aspectMask);
        }
        return;
    }

    rows = buffer_image_copy.imageExtent.height;
    rows_per_copy = rows;
    row_size = (VkDeviceSize)src_plane_bytes * buffer_image_copy.imageExtent.width
            * buffer_image_copy.imageExtent.depth * layer_count;
    /* Keep a large D32 plane relay in a bounded working set. Images that
     * may alias require a snapshot of the whole source before any write. */
    if (row_size && row_size * rows > scratch_budget && layer_count == 1
            && (list->vk_queue_flags & VK_QUEUE_GRAPHICS_BIT)
            && src_desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
            && dst_desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
            && src_desc->SampleDesc.Count == 1 && dst_desc->SampleDesc.Count == 1
            && src_sub.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT && dst_sub.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT
            && ((src_format->vk_format == VK_FORMAT_D32_SFLOAT_S8_UINT && dst_format->vk_format == VK_FORMAT_D32_SFLOAT)
                    || (src_format->vk_format == VK_FORMAT_D32_SFLOAT && dst_format->vk_format == VK_FORMAT_D32_SFLOAT_S8_UINT))
            && d3d12_image_bindings_disjoint(src_resource, dst_resource))
    {
        rows_per_copy = max(1, scratch_budget / row_size);
        TRACE("Staging %u rows of %u at a time for a D32 depth copy.\n", rows_per_copy, rows);
    }
    if (FAILED(hr = d3d12_command_list_get_transfer_scratch(list, rows_per_copy * row_size, &transfer_buffer)))
    {
        ERR("Failed to allocate transfer buffer, hr %s.\n", debugstr_hresult(hr));
        return;
    }

    vk_barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    vk_barrier.pNext = NULL;
    vk_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    vk_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    vk_barrier.buffer = transfer_buffer;
    vk_barrier.offset = 0;
    src_copy = dst_copy = buffer_image_copy;
    dst_copy.imageSubresource = dst_sub;
    dst_copy.imageSubresource.layerCount = layer_count;
    dst_copy.imageOffset.x = dst_x;
    dst_copy.imageOffset.z = dst_z;
    for (row = 0; row < rows; row += rows_per_copy)
    {
        src_copy.imageExtent.height = dst_copy.imageExtent.height = min(rows_per_copy, rows - row);
        src_copy.imageOffset.y = buffer_image_copy.imageOffset.y + row;
        dst_copy.imageOffset.y = dst_y + row;
        vk_barrier.size = src_copy.imageExtent.height * row_size;
        vk_barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        vk_barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        /* A prior copy or a prior execution of this list may still read it. */
        VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                0, NULL, 1, &vk_barrier, 0, NULL));
        VK_WORK(vkCmdCopyImageToBuffer, NULL, 1, 0, 0,
                src_resource->u.vk_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                transfer_buffer, 1, &src_copy);

        vk_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vk_barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                0, NULL, 1, &vk_barrier, 0, NULL));
        VK_WORK(vkCmdCopyBufferToImage, NULL, 1, 0, 0,
                transfer_buffer, dst_resource->u.vk_image,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &dst_copy);
        if (vkd3d_xfer_diag_on()) { __atomic_add_fetch(&vkd3d_xfer_diag.cpy_incompat_n, 1, __ATOMIC_RELAXED); vkd3d_xfer_diag_op(list->vk_command_buffer, "INCOMPAT", ((uint64_t)dst_copy.imageExtent.width << 16) | dst_copy.imageExtent.height, src_format->vk_format, dst_format->vk_format); }
    }
}

static bool validate_d3d12_box(const D3D12_BOX *box)
{
    return box->right > box->left
            && box->bottom > box->top
            && box->back > box->front;
}

static void STDMETHODCALLTYPE d3d12_command_list_CopyTextureRegion(ID3D12GraphicsCommandList6 *iface,
        const D3D12_TEXTURE_COPY_LOCATION *dst, UINT dst_x, UINT dst_y, UINT dst_z,
        const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *src_box)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    struct d3d12_resource *dst_resource, *src_resource;
    const struct vkd3d_format *src_format, *dst_format;
    const struct vkd3d_vk_device_procs *vk_procs;
    VkBufferImageCopy buffer_image_copy;
    VkImageCopy image_copy;

    TRACE("iface %p, dst %p, dst_x %u, dst_y %u, dst_z %u, src %p, src_box %p.\n",
            iface, dst, dst_x, dst_y, dst_z, src, src_box);

    if (src_box && !validate_d3d12_box(src_box))
    {
        WARN("Empty box %s.\n", debug_d3d12_box(src_box));
        return;
    }

    vk_procs = &list->device->vk_procs;

    dst_resource = unsafe_impl_from_ID3D12Resource(dst->pResource);
    src_resource = unsafe_impl_from_ID3D12Resource(src->pResource);

    d3d12_command_list_track_resource_usage(list, dst_resource);
    d3d12_command_list_track_resource_usage(list, src_resource);

    d3d12_command_list_end_current_render_pass(list);

    if (src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX
            && dst->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
    {
        VKD3D_ASSERT(d3d12_resource_is_buffer(dst_resource));
        VKD3D_ASSERT(d3d12_resource_is_texture(src_resource));

        if (!(dst_format = vkd3d_format_from_d3d12_resource_desc(list->device,
                &src_resource->desc, dst->u.PlacedFootprint.Footprint.Format)))
        {
            WARN("Invalid format %#x.\n", dst->u.PlacedFootprint.Footprint.Format);
            return;
        }

        if (dst_format->is_emulated)
        {
            FIXME("Format %#x is not supported yet.\n", dst_format->dxgi_format);
            return;
        }

        if ((dst_format->vk_aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT)
                && (dst_format->vk_aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT))
            FIXME("Depth-stencil format %#x not fully supported yet.\n", dst_format->dxgi_format);

        vk_image_buffer_copy_from_d3d12(&buffer_image_copy, &dst->u.PlacedFootprint,
                src->u.SubresourceIndex, &src_resource->desc, dst_format, src_box, dst_x, dst_y, dst_z);
        buffer_image_copy.bufferOffset += dst_resource->buffer_offset;
        VK_WORK(vkCmdCopyImageToBuffer, NULL, 1, 0, 0,
                src_resource->u.vk_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                dst_resource->u.vk_buffer, 1, &buffer_image_copy);
        if (vkd3d_xfer_diag_on()) { __atomic_add_fetch(&vkd3d_xfer_diag.cpy_i2b_n, 1, __ATOMIC_RELAXED); vkd3d_xfer_diag_op(list->vk_command_buffer, "I2B", buffer_image_copy.imageExtent.width, buffer_image_copy.imageExtent.height, dst_format->dxgi_format); }
    }
    else if (src->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT
            && dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
    {
        VKD3D_ASSERT(d3d12_resource_is_texture(dst_resource));
        VKD3D_ASSERT(d3d12_resource_is_buffer(src_resource));

        if (!(src_format = vkd3d_format_from_d3d12_resource_desc(list->device,
                &dst_resource->desc, src->u.PlacedFootprint.Footprint.Format)))
        {
            WARN("Invalid format %#x.\n", src->u.PlacedFootprint.Footprint.Format);
            return;
        }

        if (src_format->is_emulated)
        {
            FIXME("Format %#x is not supported yet.\n", src_format->dxgi_format);
            return;
        }

        if ((src_format->vk_aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT)
                && (src_format->vk_aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT))
            FIXME("Depth-stencil format %#x not fully supported yet.\n", src_format->dxgi_format);

        vk_buffer_image_copy_from_d3d12(&buffer_image_copy, &src->u.PlacedFootprint,
                dst->u.SubresourceIndex, &dst_resource->desc, src_format, src_box, dst_x, dst_y, dst_z);
        buffer_image_copy.bufferOffset += src_resource->buffer_offset;
        VK_WORK(vkCmdCopyBufferToImage, NULL, 1, 0, 0,
                src_resource->u.vk_buffer, dst_resource->u.vk_image,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &buffer_image_copy);
        if (vkd3d_xfer_diag_on()) { __atomic_add_fetch(&vkd3d_xfer_diag.cpy_b2i_n, 1, __ATOMIC_RELAXED); vkd3d_xfer_diag_op(list->vk_command_buffer, "B2I", buffer_image_copy.imageExtent.width, buffer_image_copy.imageExtent.height, src_format->dxgi_format); }
    }
    else if (src->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX
            && dst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
    {
        VKD3D_ASSERT(d3d12_resource_is_texture(dst_resource));
        VKD3D_ASSERT(d3d12_resource_is_texture(src_resource));

        dst_format = dst_resource->format;
        src_format = src_resource->format;

        if (dst_format->vk_aspect_mask != src_format->vk_aspect_mask)
        {
            d3d12_command_list_copy_incompatible_texture_region(list,
                    dst_resource, dst->u.SubresourceIndex, dst_format, dst_x, dst_y, dst_z,
                    src_resource, src->u.SubresourceIndex, src_format, src_box, 1);
            return;
        }

        vk_image_copy_from_d3d12(&image_copy, src->u.SubresourceIndex, dst->u.SubresourceIndex,
                 &src_resource->desc, &dst_resource->desc, src_format, dst_format,
                 src_box, dst_x, dst_y, dst_z);
        if ((src_format->vk_aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))
                == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))
            vk_image_subresource_layers_for_plane_copy(&image_copy.srcSubresource,
                    src_format, src->u.SubresourceIndex, &src_resource->desc);
        if ((dst_format->vk_aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))
                == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))
            vk_image_subresource_layers_for_plane_copy(&image_copy.dstSubresource,
                    dst_format, dst->u.SubresourceIndex, &dst_resource->desc);
        VK_WORK(vkCmdCopyImage, NULL, 1, 0, 0,
                src_resource->u.vk_image,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_resource->u.vk_image,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &image_copy);
        if (vkd3d_xfer_diag_on()) { __atomic_add_fetch(&vkd3d_xfer_diag.cpy_i2i_n, 1, __ATOMIC_RELAXED); vkd3d_xfer_diag_op(list->vk_command_buffer, "I2I", image_copy.extent.width, image_copy.extent.height, src_format->dxgi_format); }
    }
    else
    {
        FIXME("Copy type %#x -> %#x not implemented.\n", src->Type, dst->Type);
    }
}

static void STDMETHODCALLTYPE d3d12_command_list_CopyResource(ID3D12GraphicsCommandList6 *iface,
        ID3D12Resource *dst, ID3D12Resource *src)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    struct d3d12_resource *dst_resource, *src_resource;
    const struct vkd3d_format *dst_format, *src_format;
    const struct vkd3d_vk_device_procs *vk_procs;
    VkImageAspectFlags vk_aspect_mask;
    VkBufferCopy vk_buffer_copy;
    VkImageCopy vk_image_copy;
    unsigned int layer_count;
    unsigned int i;

    TRACE("iface %p, dst_resource %p, src_resource %p.\n", iface, dst, src);

    vk_procs = &list->device->vk_procs;

    dst_resource = unsafe_impl_from_ID3D12Resource(dst);
    src_resource = unsafe_impl_from_ID3D12Resource(src);

    d3d12_command_list_track_resource_usage(list, dst_resource);
    d3d12_command_list_track_resource_usage(list, src_resource);

    d3d12_command_list_end_current_render_pass(list);

    if (d3d12_resource_is_buffer(dst_resource))
    {
        VKD3D_ASSERT(d3d12_resource_is_buffer(src_resource));
        VKD3D_ASSERT(src_resource->desc.Width == dst_resource->desc.Width);

        vk_buffer_copy.srcOffset = src_resource->buffer_offset;
        vk_buffer_copy.dstOffset = dst_resource->buffer_offset;
        vk_buffer_copy.size = dst_resource->desc.Width;
        d3d12_command_list_copy_buffer(list, dst_resource, src_resource, &vk_buffer_copy);
    }
    else
    {
        layer_count = d3d12_resource_desc_get_layer_count(&dst_resource->desc);
        dst_format = dst_resource->format;
        src_format = src_resource->format;

        VKD3D_ASSERT(d3d12_resource_is_texture(dst_resource));
        VKD3D_ASSERT(d3d12_resource_is_texture(src_resource));
        VKD3D_ASSERT(dst_resource->desc.MipLevels == src_resource->desc.MipLevels);
        VKD3D_ASSERT(layer_count == d3d12_resource_desc_get_layer_count(&src_resource->desc));

        /* E.g., for D32_FLOAT_S8X24_UINT -> X32_TYPELESS_G8X24_UINT we just
         * need to copy the STENCIL aspect. For D32_FLOAT -> R32_FLOAT we need
         * to do a DEPTH -> COLOR copy. */
        vk_aspect_mask = src_format->vk_aspect_mask & dst_format->vk_aspect_mask;
        if (vk_aspect_mask != dst_format->vk_aspect_mask)
        {
            for (i = 0; i < dst_resource->desc.MipLevels; ++i)
            {
                d3d12_command_list_copy_incompatible_texture_region(list,
                        dst_resource, i, dst_format, 0, 0, 0,
                        src_resource, i, src_format, NULL, layer_count);
            }
            return;
        }

        for (i = 0; i < dst_resource->desc.MipLevels; ++i)
        {
            vk_image_copy_from_d3d12(&vk_image_copy, i, i, &src_resource->desc, &dst_resource->desc,
                    src_format, dst_format, NULL, 0, 0, 0);
            vk_image_copy.srcSubresource.aspectMask = vk_aspect_mask;
            vk_image_copy.srcSubresource.layerCount = layer_count;
            vk_image_copy.dstSubresource.aspectMask = vk_aspect_mask;
            vk_image_copy.dstSubresource.layerCount = layer_count;
            VK_WORK(vkCmdCopyImage, NULL, 1, 0, 0,
                    src_resource->u.vk_image,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_resource->u.vk_image,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &vk_image_copy);
            if (vkd3d_xfer_diag_on()) { __atomic_add_fetch(&vkd3d_xfer_diag.cpy_res_i2i_n, 1, __ATOMIC_RELAXED); vkd3d_xfer_diag_op(list->vk_command_buffer, "RES_I2I", vk_image_copy.extent.width, vk_image_copy.extent.height, layer_count); }
        }
    }
}

static void STDMETHODCALLTYPE d3d12_command_list_CopyTiles(ID3D12GraphicsCommandList6 *iface,
        ID3D12Resource *tiled_resource, const D3D12_TILED_RESOURCE_COORDINATE *tile_region_start_coordinate,
        const D3D12_TILE_REGION_SIZE *tile_region_size, ID3D12Resource *buffer, UINT64 buffer_offset,
        D3D12_TILE_COPY_FLAGS flags)
{
    FIXME("iface %p, tiled_resource %p, tile_region_start_coordinate %p, tile_region_size %p, "
            "buffer %p, buffer_offset %#"PRIx64", flags %#x stub!\n",
            iface, tiled_resource, tile_region_start_coordinate, tile_region_size,
            buffer, buffer_offset, flags);
}

static void STDMETHODCALLTYPE d3d12_command_list_ResolveSubresource(ID3D12GraphicsCommandList6 *iface,
        ID3D12Resource *dst, UINT dst_sub_resource_idx,
        ID3D12Resource *src, UINT src_sub_resource_idx, DXGI_FORMAT format)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    const struct vkd3d_format *src_format, *dst_format, *vk_format;
    struct d3d12_resource *dst_resource, *src_resource;
    const struct vkd3d_vk_device_procs *vk_procs;
    const struct d3d12_device *device;
    VkImageResolve vk_image_resolve;

    TRACE("iface %p, dst_resource %p, dst_sub_resource_idx %u, src_resource %p, src_sub_resource_idx %u, "
            "format %#x.\n", iface, dst, dst_sub_resource_idx, src, src_sub_resource_idx, format);

    device = list->device;
    vk_procs = &device->vk_procs;

    dst_resource = unsafe_impl_from_ID3D12Resource(dst);
    src_resource = unsafe_impl_from_ID3D12Resource(src);

    VKD3D_ASSERT(d3d12_resource_is_texture(dst_resource));
    VKD3D_ASSERT(d3d12_resource_is_texture(src_resource));

    d3d12_command_list_track_resource_usage(list, dst_resource);
    d3d12_command_list_track_resource_usage(list, src_resource);

    d3d12_command_list_end_current_render_pass(list);

    dst_format = dst_resource->format;
    src_format = src_resource->format;

    if (dst_format->type == VKD3D_FORMAT_TYPE_TYPELESS || src_format->type == VKD3D_FORMAT_TYPE_TYPELESS)
    {
        if (!(vk_format = vkd3d_format_from_d3d12_resource_desc(device, &dst_resource->desc, format)))
        {
            WARN("Invalid format %#x.\n", format);
            return;
        }
        if (dst_format->vk_format != src_format->vk_format || dst_format->vk_format != vk_format->vk_format)
        {
            FIXME("Not implemented for typeless resources.\n");
            return;
        }
    }

    /* Resolve of depth/stencil images is not supported in Vulkan. */
    if ((dst_format->vk_aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))
            || (src_format->vk_aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)))
    {
        FIXME("Resolve of depth/stencil images is not implemented yet.\n");
        return;
    }

    vk_image_subresource_layers_from_d3d12(&vk_image_resolve.srcSubresource,
            src_format, src_sub_resource_idx, src_resource->desc.MipLevels);
    memset(&vk_image_resolve.srcOffset, 0, sizeof(vk_image_resolve.srcOffset));
    vk_image_subresource_layers_from_d3d12(&vk_image_resolve.dstSubresource,
            dst_format, dst_sub_resource_idx, dst_resource->desc.MipLevels);
    memset(&vk_image_resolve.dstOffset, 0, sizeof(vk_image_resolve.dstOffset));
    vk_extent_3d_from_d3d12_miplevel(&vk_image_resolve.extent,
            &dst_resource->desc, vk_image_resolve.dstSubresource.mipLevel);

    VK_WORK(vkCmdResolveImage, NULL, 1, 0, 0,
            src_resource->u.vk_image,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_resource->u.vk_image,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &vk_image_resolve);
}

static void STDMETHODCALLTYPE d3d12_command_list_IASetPrimitiveTopology(ID3D12GraphicsCommandList6 *iface,
        D3D12_PRIMITIVE_TOPOLOGY topology)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, topology %#x.\n", iface, topology);

    if (list->primitive_topology == topology)
        return;

    list->primitive_topology = topology;
    list->graphics_pipeline_state = NULL;
}

static void STDMETHODCALLTYPE d3d12_command_list_RSSetViewports(ID3D12GraphicsCommandList6 *iface,
        UINT viewport_count, const D3D12_VIEWPORT *viewports)
{
    VkViewport vk_viewports[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    const struct vkd3d_vk_device_procs *vk_procs;
    unsigned int i;

    TRACE("iface %p, viewport_count %u, viewports %p.\n", iface, viewport_count, viewports);

    if (viewport_count > ARRAY_SIZE(vk_viewports))
        FIXME("Viewport count %u > D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE.\n", viewport_count);

    for (i = 0; i < ARRAY_SIZE(vk_viewports); ++i)
    {
        if (i >= viewport_count)
        {
            vk_viewports[i].x = 0.0f;
            vk_viewports[i].y = 0.0f;
            vk_viewports[i].width = 1.0f;
            vk_viewports[i].height = 1.0f;
            vk_viewports[i].minDepth = 0.0f;
            vk_viewports[i].maxDepth = 0.0f;
            continue;
        }

        vk_viewports[i].x = viewports[i].TopLeftX;
        vk_viewports[i].y = viewports[i].TopLeftY + viewports[i].Height;
        vk_viewports[i].width = viewports[i].Width;
        vk_viewports[i].height = -viewports[i].Height;
        vk_viewports[i].minDepth = viewports[i].MinDepth;
        vk_viewports[i].maxDepth = viewports[i].MaxDepth;

        if (vk_viewports[i].width <= 0.0f)
        {
            /* Vulkan does not support width <= 0 */
            FIXME_ONCE("Setting invalid viewport %u to zero height.\n", i);
            vk_viewports[i].width = 1.0f;
            vk_viewports[i].height = 0.0f;
        }
    }

    vk_procs = &list->device->vk_procs;
    memcpy(list->cached_viewports, vk_viewports, sizeof(vk_viewports));
    list->has_cached_viewports = true;
    VK_CALL(vkCmdSetViewport(list->vk_command_buffer, 0, ARRAY_SIZE(vk_viewports), vk_viewports));
}

static void STDMETHODCALLTYPE d3d12_command_list_RSSetScissorRects(ID3D12GraphicsCommandList6 *iface,
        UINT rect_count, const D3D12_RECT *rects)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    VkRect2D vk_rects[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    const struct vkd3d_vk_device_procs *vk_procs;
    unsigned int i;

    TRACE("iface %p, rect_count %u, rects %p.\n", iface, rect_count, rects);

    if (rect_count > ARRAY_SIZE(vk_rects))
    {
        FIXME("Rect count %u > D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE.\n", rect_count);
        rect_count = ARRAY_SIZE(vk_rects);
    }

    memset(vk_rects, 0, sizeof(vk_rects));
    for (i = 0; i < rect_count; ++i)
    {
        vk_rects[i].offset.x = rects[i].left;
        vk_rects[i].offset.y = rects[i].top;
        vk_rects[i].extent.width = rects[i].right - rects[i].left;
        vk_rects[i].extent.height = rects[i].bottom - rects[i].top;
    }

    vk_procs = &list->device->vk_procs;
    memcpy(list->cached_scissors, vk_rects, sizeof(vk_rects));
    list->has_cached_scissors = true;
    VK_CALL(vkCmdSetScissor(list->vk_command_buffer, 0, ARRAY_SIZE(vk_rects), vk_rects));
}

static void STDMETHODCALLTYPE d3d12_command_list_OMSetBlendFactor(ID3D12GraphicsCommandList6 *iface,
        const FLOAT blend_factor[4])
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    const struct vkd3d_vk_device_procs *vk_procs;

    TRACE("iface %p, blend_factor %p.\n", iface, blend_factor);

    vk_procs = &list->device->vk_procs;
    VK_CALL(vkCmdSetBlendConstants(list->vk_command_buffer, blend_factor));
}

static void STDMETHODCALLTYPE d3d12_command_list_OMSetStencilRef(ID3D12GraphicsCommandList6 *iface,
        UINT stencil_ref)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    const struct vkd3d_vk_device_procs *vk_procs;

    TRACE("iface %p, stencil_ref %u.\n", iface, stencil_ref);

    vk_procs = &list->device->vk_procs;
    VK_CALL(vkCmdSetStencilReference(list->vk_command_buffer, VK_STENCIL_FRONT_AND_BACK, stencil_ref));
}

static void STDMETHODCALLTYPE d3d12_command_list_SetPipelineState(ID3D12GraphicsCommandList6 *iface,
        ID3D12PipelineState *pipeline_state)
{
    struct d3d12_pipeline_state *state = unsafe_impl_from_ID3D12PipelineState(pipeline_state);
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, pipeline_state %p.\n", iface, pipeline_state);

    if (list->state == state)
        return;

    d3d12_command_list_invalidate_bindings(list, state);

    list->state = state;
}

static bool is_ds_multiplanar_resolvable(unsigned int first_state, unsigned int second_state)
{
    /* Only combinations of depth/stencil read/write are supported. */
    return first_state == second_state
            || ((first_state & (D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_DEPTH_WRITE))
            && (second_state & (D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_DEPTH_WRITE)));
}

static unsigned int d3d12_find_ds_multiplanar_transition(const D3D12_RESOURCE_BARRIER *barriers,
        unsigned int i, unsigned int barrier_count, unsigned int sub_resource_count)
{
    unsigned int sub_resource_idx = barriers[i].u.Transition.Subresource;
    unsigned int j;

    for (j = i + 1; j < barrier_count; ++j)
    {
        if (barriers[j].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION
                && barriers[j].u.Transition.pResource == barriers[i].u.Transition.pResource
                && sub_resource_idx % sub_resource_count == barriers[j].u.Transition.Subresource % sub_resource_count)
        {
            /* Second barrier must be for a different plane. */
            if (barriers[j].u.Transition.Subresource == sub_resource_idx)
                return 0;

            /* Validate the second barrier and check if the combination of two states is supported. */
            if (!is_valid_resource_state(barriers[j].u.Transition.StateBefore)
                    || !is_ds_multiplanar_resolvable(barriers[i].u.Transition.StateBefore, barriers[j].u.Transition.StateBefore)
                    || !is_valid_resource_state(barriers[j].u.Transition.StateAfter)
                    || !is_ds_multiplanar_resolvable(barriers[i].u.Transition.StateAfter, barriers[j].u.Transition.StateAfter)
                    || barriers[j].u.Transition.Subresource >= sub_resource_count * 2u)
                return 0;

            return j;
        }
    }
    return 0;
}

static bool d3d12_command_list_batch_uav_indirect_barriers(struct d3d12_command_list *list,
        const D3D12_RESOURCE_BARRIER *barriers)
{
    const D3D12_RESOURCE_TRANSITION_BARRIER *transition = &barriers[1].u.Transition;
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    const struct vkd3d_vulkan_info *vk_info = &list->device->vk_info;
    VkBufferMemoryBarrier buffer = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    VkMemoryBarrier memory = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    VkPipelineStageFlags shader_stages, indirect_stages;
    struct d3d12_resource *resource;

    if (barriers[0].Type != D3D12_RESOURCE_BARRIER_TYPE_UAV || barriers[0].u.UAV.pResource
            || barriers[1].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION
            || barriers[0].Flags || barriers[1].Flags
            || transition->StateBefore != D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT
            || transition->StateAfter != D3D12_RESOURCE_STATE_UNORDERED_ACCESS
            || transition->Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES
            || !(resource = unsafe_impl_from_ID3D12Resource(transition->pResource))
            || !d3d12_resource_is_buffer(resource) || (resource->flags & VKD3D_RESOURCE_SPARSE_BUFFER))
        return false;

    vk_barrier_parameters_from_d3d12_resource_state(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 0,
            NULL, list->vk_queue_flags, vk_info, &memory.srcAccessMask, &shader_stages, NULL, list->device);
    memory.dstAccessMask = memory.srcAccessMask;
    vk_barrier_parameters_from_d3d12_resource_state(D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, 0,
            resource, list->vk_queue_flags, vk_info, &buffer.srcAccessMask, &indirect_stages, NULL, list->device);
    buffer.dstAccessMask = memory.dstAccessMask;
    buffer.srcQueueFamilyIndex = buffer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    buffer.buffer = resource->u.vk_buffer;
    buffer.size = VK_WHOLE_SIZE;

    /* Both dependencies target the same shader stages and there is no
     * intervening access or image layout transition. Keep the memory
     * dependency global and the indirect dependency scoped to the buffer. */
    TRACE("Combining global UAV and indirect buffer dependencies on list %p.\n", list);
    d3d12_command_list_track_resource_usage(list, resource);
    VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, shader_stages | indirect_stages,
            shader_stages, 0, 1, &memory, 1, &buffer, 0, NULL));
    return true;
}

static unsigned int d3d12_command_list_batch_uav_buffer_barriers(struct d3d12_command_list *list,
        unsigned int count, const D3D12_RESOURCE_BARRIER *barriers)
{
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    VkBufferMemoryBarrier buffers[32];
    VkPipelineStageFlags stages;
    VkAccessFlags access;
    unsigned int n, i;

    vk_barrier_parameters_from_d3d12_resource_state(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 0,
            NULL, list->vk_queue_flags, &list->device->vk_info, &access, &stages, NULL, list->device);
    for (n = 0; n < min(count, ARRAY_SIZE(buffers)); ++n)
    {
        struct d3d12_resource *resource;

        if (barriers[n].Type != D3D12_RESOURCE_BARRIER_TYPE_UAV || barriers[n].Flags
                || !(resource = unsafe_impl_from_ID3D12Resource(barriers[n].u.UAV.pResource))
                || !d3d12_resource_is_buffer(resource)
                || (resource->flags & (VKD3D_RESOURCE_SPARSE_BUFFER | VKD3D_RESOURCE_INITIAL_STATE_TRANSITION)))
            break;

        buffers[n] = (VkBufferMemoryBarrier){VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, NULL,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                resource->u.vk_buffer, 0, VK_WHOLE_SIZE};
    }
    if (n < 2) return 0;

    for (i = 0; i < n; ++i)
        d3d12_command_list_track_resource_usage(list, unsafe_impl_from_ID3D12Resource(barriers[i].u.UAV.pResource));

    /* Each dependency has the same access and stage scopes. Keep the
     * dependency per buffer and leave any layout transition to the caller. */
    TRACE("Combining %u UAV buffer dependencies on list %p.\n", n, list);
    VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, stages,
            stages, 0, 0, NULL, n, buffers, 0, NULL));
    return n;
}

struct d3d12_image_barrier_batch
{
    VkImageMemoryBarrier barriers[16];
    const struct d3d12_resource *resources[16];
    VkPipelineStageFlags src_stages, dst_stages;
    unsigned int count;
};

static void d3d12_command_list_flush_image_barriers(struct d3d12_command_list *list,
        struct d3d12_image_barrier_batch *batch)
{
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;

    if (batch->count > 1)
        TRACE("Combining %u image dependencies on list %p.\n", batch->count, list);
    VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, batch->src_stages, batch->dst_stages, 0,
            0, NULL, 0, NULL, batch->count, batch->barriers));
    batch->count = 0;
}

static bool d3d12_image_barriers_are_independent(const struct d3d12_image_barrier_batch *batch,
        const struct d3d12_resource *resource, VkPipelineStageFlags src_stages, VkPipelineStageFlags dst_stages)
{
    const struct d3d12_resource *other;
    unsigned int i;

    if (!batch->count)
        return true;
    if (batch->count == ARRAY_SIZE(batch->barriers) || batch->src_stages != src_stages || batch->dst_stages != dst_stages)
        return false;

    /* A transition can access image memory. Preserve ordering for repeated
     * images and for distinct images whose placed allocations may overlap. */
    for (i = 0; i < batch->count; ++i)
    {
        other = batch->resources[i];
        if (other->u.vk_image == resource->u.vk_image)
            return false;
        if (other->heap->vk_memory == resource->heap->vk_memory
                && (!other->heap_size || !resource->heap_size
                || (other->heap_offset < resource->heap_offset + resource->heap_size
                && resource->heap_offset < other->heap_offset + other->heap_size)))
            return false;
    }
    return true;
}

struct d3d12_buffer_barrier_batch
{
    VkBufferMemoryBarrier barriers[64];
    VkPipelineStageFlags src_stages;
    VkPipelineStageFlags dst_stages;
    unsigned int count;
};

static void d3d12_command_list_flush_buffer_barriers(struct d3d12_command_list *list,
        struct d3d12_buffer_barrier_batch *batch)
{
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;

    if (!batch->count)
        return;
    VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, batch->src_stages, batch->dst_stages, 0,
            0, NULL, batch->count, batch->barriers, 0, NULL));
    batch->count = 0;
}

static void STDMETHODCALLTYPE d3d12_command_list_ResourceBarrier(ID3D12GraphicsCommandList6 *iface,
        UINT barrier_count, const D3D12_RESOURCE_BARRIER *barriers)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    bool have_aliasing_barriers = false, have_split_barriers = false;
    const struct vkd3d_vk_device_procs *vk_procs;
    const struct vkd3d_vulkan_info *vk_info;
    struct d3d12_image_barrier_batch images;
    struct d3d12_buffer_barrier_batch buf_barriers;
    bool *multiplanar_handled = NULL;
    unsigned int i;

    TRACE("iface %p, barrier_count %u, barriers %p.\n", iface, barrier_count, barriers);

    vk_procs = &list->device->vk_procs;
    vk_info = &list->device->vk_info;

    d3d12_command_list_end_current_render_pass(list);

    if (barrier_count == 2 && d3d12_command_list_batch_uav_indirect_barriers(list, barriers))
        return;

    images.count = 0;
    buf_barriers.count = 0;
    for (i = 0; i < barrier_count; ++i)
    {
        unsigned int sub_resource_idx = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        VkPipelineStageFlags src_stage_mask = 0, dst_stage_mask = 0;
        VkAccessFlags src_access_mask = 0, dst_access_mask = 0;
        const D3D12_RESOURCE_BARRIER *current = &barriers[i];
        VkImageLayout layout_before, layout_after;
        struct d3d12_resource *resource;
        unsigned int batched;

        if (images.count && (current->Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || current->Flags))
            d3d12_command_list_flush_image_barriers(list, &images);

        if (i + 1 < barrier_count && current[0].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV
                && current[1].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV
                && (d3d12_command_list_flush_buffer_barriers(list, &buf_barriers),
                    (batched = d3d12_command_list_batch_uav_buffer_barriers(list, barrier_count - i, current))))
        {
            i += batched - 1;
            continue;
        }

        have_split_barriers = have_split_barriers
                || (current->Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY)
                || (current->Flags & D3D12_RESOURCE_BARRIER_FLAG_END_ONLY);

        if (current->Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY)
            continue;

        switch (current->Type)
        {
            case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION:
            {
                unsigned int state_before, state_after, stencil_state_before = 0, stencil_state_after = 0;
                const D3D12_RESOURCE_TRANSITION_BARRIER *transition = &current->u.Transition;

                if (!is_valid_resource_state(transition->StateBefore))
                {
                    d3d12_command_list_mark_as_invalid(list,
                            "Invalid StateBefore %#x (barrier %u).", transition->StateBefore, i);
                    continue;
                }
                if (!is_valid_resource_state(transition->StateAfter))
                {
                    d3d12_command_list_mark_as_invalid(list,
                            "Invalid StateAfter %#x (barrier %u).", transition->StateAfter, i);
                    continue;
                }

                if (!(resource = unsafe_impl_from_ID3D12Resource(transition->pResource)))
                {
                    d3d12_command_list_mark_as_invalid(list, "A resource pointer is NULL.");
                    continue;
                }

                if (multiplanar_handled && multiplanar_handled[i])
                    continue;

                state_before = transition->StateBefore;
                state_after = transition->StateAfter;

                sub_resource_idx = transition->Subresource;

                if (sub_resource_idx != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES
                        && (resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
                {
                    unsigned int sub_resource_count = d3d12_resource_desc_get_sub_resource_count(&resource->desc);
                    unsigned int j = d3d12_find_ds_multiplanar_transition(barriers, i, barrier_count, sub_resource_count);
                    if (j && (multiplanar_handled || (multiplanar_handled = vkd3d_calloc(barrier_count, sizeof(*multiplanar_handled)))))
                    {
                        multiplanar_handled[j] = true;
                        if (sub_resource_idx >= sub_resource_count)
                        {
                            sub_resource_idx -= sub_resource_count;
                            /* The stencil barrier is at i, depth at j. */
                            state_before = barriers[j].u.Transition.StateBefore;
                            state_after = barriers[j].u.Transition.StateAfter;
                            stencil_state_before = transition->StateBefore;
                            stencil_state_after = transition->StateAfter;
                        }
                        else
                        {
                            /* Depth at i, stencil at j. */
                            stencil_state_before = barriers[j].u.Transition.StateBefore;
                            stencil_state_after = barriers[j].u.Transition.StateAfter;
                        }
                    }
                    else if (sub_resource_idx >= sub_resource_count)
                    {
                        FIXME_ONCE("Unhandled sub-resource idx %u.\n", sub_resource_idx);
                        continue;
                    }
                }

                if (!vk_barrier_parameters_from_d3d12_resource_state(state_before, stencil_state_before,
                        resource, list->vk_queue_flags, vk_info, &src_access_mask,
                        &src_stage_mask, &layout_before, list->device))
                {
                    FIXME("Unhandled state %#x.\n", state_before);
                    continue;
                }
                if (!vk_barrier_parameters_from_d3d12_resource_state(state_after, stencil_state_after,
                        resource, list->vk_queue_flags, vk_info, &dst_access_mask,
                        &dst_stage_mask, &layout_after, list->device))
                {
                    FIXME("Unhandled state %#x.\n", state_after);
                    continue;
                }

                TRACE("Transition barrier (resource %p, subresource %#x, before %#x, after %#x).\n",
                        resource, transition->Subresource, transition->StateBefore, transition->StateAfter);
                break;
            }

            case D3D12_RESOURCE_BARRIER_TYPE_UAV:
            {
                const D3D12_RESOURCE_UAV_BARRIER *uav = &current->u.UAV;
                VkPipelineStageFlags stage_mask;
                VkImageLayout image_layout;
                VkAccessFlags access_mask;
                static int legacy_uav = -1;

                if (legacy_uav < 0)
                {
                    const char *e = getenv("XS_LEGACY_UAV_BARRIER");
                    legacy_uav = (e && e[0] == '1' && !e[1]) ? 1 : 0;
                }
                resource = unsafe_impl_from_ID3D12Resource(uav->pResource);
                vk_barrier_parameters_from_d3d12_resource_state(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 0,
                        resource, list->vk_queue_flags, vk_info, &access_mask,
                        &stage_mask, &image_layout, list->device);
                if (legacy_uav)
                {
                    src_access_mask = VK_ACCESS_MEMORY_WRITE_BIT;
                    dst_access_mask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
                    src_stage_mask = dst_stage_mask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
                }
                else
                {
                    src_access_mask = VK_ACCESS_SHADER_WRITE_BIT;
                    dst_access_mask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
                    src_stage_mask = dst_stage_mask = stage_mask ? stage_mask : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
                }
                layout_before = layout_after = image_layout;

                TRACE("UAV barrier (resource %p).\n", resource);
                break;
            }

            case D3D12_RESOURCE_BARRIER_TYPE_ALIASING:
            {
                const D3D12_RESOURCE_ALIASING_BARRIER *alias = &current->u.Aliasing;
                const struct d3d12_resource *before = unsafe_impl_from_ID3D12Resource(alias->pResourceBefore);
                const struct d3d12_resource *after = unsafe_impl_from_ID3D12Resource(alias->pResourceAfter);

                if (!before || !after || !d3d12_resource_is_buffer(before) || !d3d12_resource_is_buffer(after))
                {
                    have_aliasing_barriers = true;
                    continue;
                }

                /* The buffer handles can name the same memory. A barrier
                 * scoped to either handle alone cannot order both accesses. */
                src_access_mask = VK_ACCESS_MEMORY_WRITE_BIT;
                dst_access_mask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
                src_stage_mask = dst_stage_mask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
                resource = NULL;
                break;
            }
            default:
                WARN("Invalid barrier type %#x.\n", current->Type);
                continue;
        }

        if (resource)
        {
            if (images.count && (d3d12_resource_is_buffer(resource)
                    || (resource->flags & VKD3D_RESOURCE_INITIAL_STATE_TRANSITION)))
                d3d12_command_list_flush_image_barriers(list, &images);
            d3d12_command_list_track_resource_usage(list, resource);
        }

        if (!resource || (resource->flags & VKD3D_RESOURCE_SPARSE_BUFFER))
        {
            VkMemoryBarrier vk_barrier;

            d3d12_command_list_flush_buffer_barriers(list, &buf_barriers);
            vk_barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            vk_barrier.pNext = NULL;
            vk_barrier.srcAccessMask = src_access_mask;
            vk_barrier.dstAccessMask = dst_access_mask;

            VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, src_stage_mask, dst_stage_mask, 0,
                    1, &vk_barrier, 0, NULL, 0, NULL));
        }
        else if (d3d12_resource_is_buffer(resource))
        {
            VkBufferMemoryBarrier vk_barrier;

            vk_barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            vk_barrier.pNext = NULL;
            vk_barrier.srcAccessMask = src_access_mask;
            vk_barrier.dstAccessMask = dst_access_mask;
            vk_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            vk_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            vk_barrier.buffer = resource->u.vk_buffer;
            vk_barrier.offset = 0;
            vk_barrier.size = VK_WHOLE_SIZE;

            if (buf_barriers.count && (buf_barriers.count == ARRAY_SIZE(buf_barriers.barriers)
                    || buf_barriers.src_stages != src_stage_mask
                    || buf_barriers.dst_stages != dst_stage_mask))
                d3d12_command_list_flush_buffer_barriers(list, &buf_barriers);
            buf_barriers.src_stages = src_stage_mask;
            buf_barriers.dst_stages = dst_stage_mask;
            buf_barriers.barriers[buf_barriers.count++] = vk_barrier;
        }
        else
        {
            VkImageMemoryBarrier vk_barrier;

            d3d12_command_list_flush_buffer_barriers(list, &buf_barriers);

            vk_barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            vk_barrier.pNext = NULL;
            vk_barrier.srcAccessMask = src_access_mask;
            vk_barrier.dstAccessMask = dst_access_mask;
            vk_barrier.oldLayout = layout_before;
            vk_barrier.newLayout = layout_after;
            vk_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            vk_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            vk_barrier.image = resource->u.vk_image;

            vk_barrier.subresourceRange.aspectMask = resource->format->vk_aspect_mask;
            if (sub_resource_idx == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
            {
                vk_barrier.subresourceRange.baseMipLevel = 0;
                vk_barrier.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
                vk_barrier.subresourceRange.baseArrayLayer = 0;
                vk_barrier.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
            }
            else
            {
                /* FIXME: Some formats in D3D12 are planar. Each plane is a separate sub-resource. */
                if (sub_resource_idx >= d3d12_resource_desc_get_sub_resource_count(&resource->desc))
                {
                    FIXME_ONCE("Unhandled sub-resource idx %u.\n", sub_resource_idx);
                    continue;
                }

                vk_barrier.subresourceRange.baseMipLevel = sub_resource_idx % resource->desc.MipLevels;
                vk_barrier.subresourceRange.levelCount = 1;
                vk_barrier.subresourceRange.baseArrayLayer = sub_resource_idx / resource->desc.MipLevels;
                vk_barrier.subresourceRange.layerCount = 1;
            }

            if ((images.count || i + 1 < barrier_count) && current->Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION
                    && !current->Flags && vk_barrier.subresourceRange.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT
                    && resource->heap && !(resource->flags & VKD3D_RESOURCE_EXTERNAL)
                    && !(resource->heap->desc.Flags & (D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER)))
            {
                if (!d3d12_image_barriers_are_independent(&images, resource, src_stage_mask, dst_stage_mask))
                    d3d12_command_list_flush_image_barriers(list, &images);
                images.src_stages = src_stage_mask;
                images.dst_stages = dst_stage_mask;
                images.resources[images.count] = resource;
                images.barriers[images.count++] = vk_barrier;
            }
            else
            {
                if (images.count)
                    d3d12_command_list_flush_image_barriers(list, &images);
                VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, src_stage_mask, dst_stage_mask, 0,
                        0, NULL, 0, NULL, 1, &vk_barrier));
            }
        }
    }
    if (images.count)
        d3d12_command_list_flush_image_barriers(list, &images);
    if (buf_barriers.count)
        d3d12_command_list_flush_buffer_barriers(list, &buf_barriers);

    vkd3d_free(multiplanar_handled);

    if (have_aliasing_barriers)
        FIXME_ONCE("Aliasing barriers not implemented yet.\n");

    /* Vulkan doesn't support split barriers. */
    if (have_split_barriers)
        WARN("Issuing split barrier(s) on D3D12_RESOURCE_BARRIER_FLAG_END_ONLY.\n");
}

static void STDMETHODCALLTYPE d3d12_command_list_ExecuteBundle(ID3D12GraphicsCommandList6 *iface,
        ID3D12GraphicsCommandList *command_list)
{
    FIXME("iface %p, command_list %p stub!\n", iface, command_list);
}

static void STDMETHODCALLTYPE d3d12_command_list_SetDescriptorHeaps(ID3D12GraphicsCommandList6 *iface,
        UINT heap_count, ID3D12DescriptorHeap *const *heaps)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    UINT i;

    TRACE("iface %p, heap_count %u, heaps %p.\n", iface, heap_count, heaps);

    list->bound_cbv_srv_uav_heap = NULL;
    list->bound_sampler_heap = NULL;

    for (i = 0; i < heap_count; ++i)
    {
        struct d3d12_descriptor_heap *heap = unsafe_impl_from_ID3D12DescriptorHeap(heaps[i]);
        if (!heap)
            continue;
        command_list_add_descriptor_heap(list, heap);
        if (heap->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
            list->bound_cbv_srv_uav_heap = heap;
        else if (heap->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
            list->bound_sampler_heap = heap;
    }
}

static void d3d12_command_list_set_root_signature(struct d3d12_command_list *list,
        enum vkd3d_pipeline_bind_point bind_point, const struct d3d12_root_signature *root_signature)
{
    struct vkd3d_pipeline_bindings *bindings = &list->pipeline_bindings[bind_point];

    if (bindings->root_signature == root_signature)
        return;

    if (root_signature && root_signature->ssbo_root_srv)
        memset(bindings->root_bias, 0, root_signature->root_descriptor_count * sizeof(*bindings->root_bias));
    bindings->root_signature = root_signature;

    d3d12_command_list_invalidate_root_parameters(list, bind_point);
}

static void STDMETHODCALLTYPE d3d12_command_list_SetComputeRootSignature(ID3D12GraphicsCommandList6 *iface,
        ID3D12RootSignature *root_signature)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, root_signature %p.\n", iface, root_signature);

    d3d12_command_list_set_root_signature(list, VKD3D_PIPELINE_BIND_POINT_COMPUTE,
            unsafe_impl_from_ID3D12RootSignature(root_signature));
}

static void STDMETHODCALLTYPE d3d12_command_list_SetGraphicsRootSignature(ID3D12GraphicsCommandList6 *iface,
        ID3D12RootSignature *root_signature)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, root_signature %p.\n", iface, root_signature);

    d3d12_command_list_set_root_signature(list, VKD3D_PIPELINE_BIND_POINT_GRAPHICS,
            unsafe_impl_from_ID3D12RootSignature(root_signature));
}

static void d3d12_command_list_set_descriptor_table(struct d3d12_command_list *list,
        enum vkd3d_pipeline_bind_point bind_point, unsigned int index, D3D12_GPU_DESCRIPTOR_HANDLE base_descriptor,
        uint32_t guest_offset)
{
    struct vkd3d_pipeline_bindings *bindings = &list->pipeline_bindings[bind_point];
    const struct d3d12_root_signature *root_signature = bindings->root_signature;
    struct d3d12_descriptor_heap *descriptor_heap;
    struct d3d12_desc *desc;

    VKD3D_ASSERT(root_signature_get_descriptor_table(root_signature, index));

    VKD3D_ASSERT(index < ARRAY_SIZE(bindings->descriptor_tables));
    desc = d3d12_desc_from_gpu_handle(base_descriptor);

    if (bindings->descriptor_tables[index] == desc && bindings->guest_descriptor_tables[index] == guest_offset)
        return;

    descriptor_heap = d3d12_desc_get_descriptor_heap(desc);
    if (!(descriptor_heap->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE))
    {
        /* GetGPUDescriptorHandleForHeapStart() returns a null handle in this case,
         * but a CPU handle could be passed. */
        WARN("Descriptor heap %p is not shader visible.\n", descriptor_heap);
        return;
    }
    command_list_add_descriptor_heap(list, descriptor_heap);

    bindings->descriptor_tables[index] = desc;
    bindings->guest_descriptor_tables[index] = guest_offset;
    bindings->descriptor_table_dirty_mask |= (uint64_t)1 << index;
    bindings->descriptor_table_active_mask |= (uint64_t)1 << index;
}

static void STDMETHODCALLTYPE d3d12_command_list_SetComputeRootDescriptorTable(ID3D12GraphicsCommandList6 *iface,
        UINT root_parameter_index, D3D12_GPU_DESCRIPTOR_HANDLE base_descriptor)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, root_parameter_index %u, base_descriptor %s.\n",
            iface, root_parameter_index, debug_gpu_handle(base_descriptor));

    d3d12_command_list_set_descriptor_table(list, VKD3D_PIPELINE_BIND_POINT_COMPUTE,
            root_parameter_index, base_descriptor, 0);
}

static void STDMETHODCALLTYPE d3d12_command_list_SetGraphicsRootDescriptorTable(ID3D12GraphicsCommandList6 *iface,
        UINT root_parameter_index, D3D12_GPU_DESCRIPTOR_HANDLE base_descriptor)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, root_parameter_index %u, base_descriptor %s.\n",
            iface, root_parameter_index, debug_gpu_handle(base_descriptor));

    d3d12_command_list_set_descriptor_table(list, VKD3D_PIPELINE_BIND_POINT_GRAPHICS,
            root_parameter_index, base_descriptor, 0);
}

void CDECL d3d12_command_list_set_scarlett_descriptor_table(ID3D12GraphicsCommandList *iface,
        BOOL compute, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE handle, UINT guest_index)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6((ID3D12GraphicsCommandList6 *)iface);

    d3d12_command_list_set_descriptor_table(list,
            compute ? VKD3D_PIPELINE_BIND_POINT_COMPUTE : VKD3D_PIPELINE_BIND_POINT_GRAPHICS,
            index, handle, guest_index + 1);
}

void CDECL vkd3d_scarlett_set_quad_mask(ID3D12GraphicsCommandList *iface,
        ID3D12RootSignature *signature, UINT mask)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6((ID3D12GraphicsCommandList6 *)iface);
    const struct d3d12_root_signature *root = unsafe_impl_from_ID3D12RootSignature(signature);
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;

    if (!root || !root->quad_mask_offset || root->device != list->device) return;
    VK_CALL(vkCmdPushConstants(list->vk_command_buffer, root->vk_pipeline_layout,
            VK_SHADER_STAGE_ALL, root->quad_mask_offset, sizeof(mask), &mask));
}

static void d3d12_command_list_set_root_constants(struct d3d12_command_list *list,
        enum vkd3d_pipeline_bind_point bind_point, unsigned int index, unsigned int offset,
        unsigned int count, const void *data)
{
    const struct d3d12_root_signature *root_signature = list->pipeline_bindings[bind_point].root_signature;
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    const struct d3d12_root_constant *c;

    c = root_signature_get_32bit_constants(root_signature, index);
    VK_CALL(vkCmdPushConstants(list->vk_command_buffer, root_signature->vk_pipeline_layout,
            c->stage_flags, c->offset + offset * sizeof(uint32_t), count * sizeof(uint32_t), data));
}

static void STDMETHODCALLTYPE d3d12_command_list_SetComputeRoot32BitConstant(ID3D12GraphicsCommandList6 *iface,
        UINT root_parameter_index, UINT data, UINT dst_offset)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, root_parameter_index %u, data 0x%08x, dst_offset %u.\n",
            iface, root_parameter_index, data, dst_offset);

    d3d12_command_list_set_root_constants(list, VKD3D_PIPELINE_BIND_POINT_COMPUTE,
            root_parameter_index, dst_offset, 1, &data);
}

static void STDMETHODCALLTYPE d3d12_command_list_SetGraphicsRoot32BitConstant(ID3D12GraphicsCommandList6 *iface,
        UINT root_parameter_index, UINT data, UINT dst_offset)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, root_parameter_index %u, data 0x%08x, dst_offset %u.\n",
            iface, root_parameter_index, data, dst_offset);

    d3d12_command_list_set_root_constants(list, VKD3D_PIPELINE_BIND_POINT_GRAPHICS,
            root_parameter_index, dst_offset, 1, &data);
}

static void STDMETHODCALLTYPE d3d12_command_list_SetComputeRoot32BitConstants(ID3D12GraphicsCommandList6 *iface,
        UINT root_parameter_index, UINT constant_count, const void *data, UINT dst_offset)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, root_parameter_index %u, constant_count %u, data %p, dst_offset %u.\n",
            iface, root_parameter_index, constant_count, data, dst_offset);

    d3d12_command_list_set_root_constants(list, VKD3D_PIPELINE_BIND_POINT_COMPUTE,
            root_parameter_index, dst_offset, constant_count, data);
}

static void STDMETHODCALLTYPE d3d12_command_list_SetGraphicsRoot32BitConstants(ID3D12GraphicsCommandList6 *iface,
        UINT root_parameter_index, UINT constant_count, const void *data, UINT dst_offset)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, root_parameter_index %u, constant_count %u, data %p, dst_offset %u.\n",
            iface, root_parameter_index, constant_count, data, dst_offset);

    d3d12_command_list_set_root_constants(list, VKD3D_PIPELINE_BIND_POINT_GRAPHICS,
            root_parameter_index, dst_offset, constant_count, data);
}

static void d3d12_command_list_set_root_cbv(struct d3d12_command_list *list,
        enum vkd3d_pipeline_bind_point bind_point, unsigned int index, D3D12_GPU_VIRTUAL_ADDRESS gpu_address)
{
    struct vkd3d_pipeline_bindings *bindings = &list->pipeline_bindings[bind_point];
    const struct d3d12_root_signature *root_signature = bindings->root_signature;
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    const struct vkd3d_vulkan_info *vk_info = &list->device->vk_info;
    const struct d3d12_root_parameter *root_parameter;
    struct VkWriteDescriptorSet descriptor_write;
    struct VkDescriptorBufferInfo buffer_info;
    struct d3d12_resource *resource;

    root_parameter = root_signature_get_root_descriptor(root_signature, index);
    VKD3D_ASSERT(root_parameter->parameter_type == D3D12_ROOT_PARAMETER_TYPE_CBV);

    if (gpu_address)
    {
        resource = vkd3d_gpu_va_allocator_dereference(&list->device->gpu_va_allocator, gpu_address);
        buffer_info.buffer = resource->u.vk_buffer;
        buffer_info.offset = gpu_address - resource->gpu_address;
        buffer_info.range = resource->desc.Width - buffer_info.offset;
        buffer_info.range = min(buffer_info.range, vk_info->device_limits.maxUniformBufferRange);
        buffer_info.offset += resource->buffer_offset;
    }
    else
    {
        buffer_info.buffer = list->device->null_resources.vk_buffer;
        buffer_info.offset = 0;
        buffer_info.range = VK_WHOLE_SIZE;
    }

    if (vk_info->KHR_push_descriptor)
    {
        vk_write_descriptor_set_from_root_descriptor(&descriptor_write, root_parameter, NULL, NULL, &buffer_info);
        VK_CALL(vkCmdPushDescriptorSetKHR(list->vk_command_buffer, bindings->vk_bind_point,
                root_signature->vk_pipeline_layout, 0, 1, &descriptor_write));
    }
    else
    {
        d3d12_command_list_prepare_descriptors(list, bind_point);
        vk_write_descriptor_set_from_root_descriptor(&descriptor_write,
                root_parameter, bindings->descriptor_sets, NULL, &buffer_info);
        VK_CALL(vkUpdateDescriptorSets(list->device->vk_device, 1, &descriptor_write, 0, NULL));

        VKD3D_ASSERT(index < ARRAY_SIZE(bindings->push_descriptors));
        bindings->push_descriptors[index].u.cbv.vk_buffer = buffer_info.buffer;
        bindings->push_descriptors[index].u.cbv.offset = buffer_info.offset;
        bindings->push_descriptors[index].u.cbv.range = buffer_info.range;
        bindings->push_descriptor_dirty_mask |= 1u << index;
        bindings->push_descriptor_active_mask |= 1u << index;
    }
}

static void STDMETHODCALLTYPE d3d12_command_list_SetComputeRootConstantBufferView(
        ID3D12GraphicsCommandList6 *iface, UINT root_parameter_index, D3D12_GPU_VIRTUAL_ADDRESS address)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, root_parameter_index %u, address %#"PRIx64".\n",
            iface, root_parameter_index, address);

    d3d12_command_list_set_root_cbv(list, VKD3D_PIPELINE_BIND_POINT_COMPUTE, root_parameter_index, address);
}

static void STDMETHODCALLTYPE d3d12_command_list_SetGraphicsRootConstantBufferView(
        ID3D12GraphicsCommandList6 *iface, UINT root_parameter_index, D3D12_GPU_VIRTUAL_ADDRESS address)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, root_parameter_index %u, address %#"PRIx64".\n",
            iface, root_parameter_index, address);

    d3d12_command_list_set_root_cbv(list, VKD3D_PIPELINE_BIND_POINT_GRAPHICS, root_parameter_index, address);
}

static bool d3d12_command_allocator_get_buffer_view(struct d3d12_command_allocator *allocator,
        const struct vkd3d_raw_buffer_view *view, DXGI_FORMAT format, VkBufferView *handle)
{
    struct d3d12_device *device = allocator->device;
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    struct vkd3d_root_buffer_view *entry;
    uint64_t identity, hash;

    if (!view->buffer)
    {
        *handle = VK_NULL_HANDLE;
        return true;
    }

    identity = view->serial ? view->serial : (uint64_t)view->buffer;
    hash = (identity * 0x9e3779b97f4a7c15ull) ^ (view->offset * 0xc2b2ae3d27d4eb4full)
            ^ ((format ^ DXGI_FORMAT_R32_UINT) * 0x27d4eb2f165667c5ull);
    entry = &allocator->root_buffer_views[(hash >> 40) & (ARRAY_SIZE(allocator->root_buffer_views) - 1)];
    if (entry->handle && entry->view.serial == view->serial && entry->view.buffer == view->buffer
            && entry->view.offset == view->offset && entry->view.range == view->range && entry->format == format)
    {
        *handle = entry->handle;
        return true;
    }

    if (!(format == DXGI_FORMAT_R32_UINT ? vkd3d_create_raw_buffer_view(device, view, handle)
            : vkd3d_create_typed_root_buffer_view(device, view, format, handle)))
    {
        ERR("Failed to create buffer view.\n");
        return false;
    }
    if (!d3d12_command_allocator_add_buffer_view(allocator, *handle))
    {
        ERR("Failed to add buffer view.\n");
        VK_CALL(vkDestroyBufferView(device->vk_device, *handle, NULL));
        return false;
    }

    /* A collision replaces the lookup entry. Already recorded commands keep
     * their views in the allocator's owning array until it can be reset. */
    entry->view = *view;
    entry->handle = *handle;
    entry->format = format;
    TRACE("Added allocator root view %#"PRIx64" for buffer %#"PRIx64" at %#"PRIx64".\n",
            (uint64_t)*handle, (uint64_t)view->buffer, view->offset);
    return true;
}

static bool d3d12_command_allocator_get_raw_buffer_view(struct d3d12_command_allocator *allocator,
        const struct vkd3d_raw_buffer_view *view, VkBufferView *handle)
{
    return d3d12_command_allocator_get_buffer_view(allocator, view, DXGI_FORMAT_R32_UINT, handle);
}

static bool d3d12_command_allocator_get_root_buffer_view(struct d3d12_command_allocator *allocator,
        D3D12_GPU_VIRTUAL_ADDRESS address, D3D12_ROOT_PARAMETER_TYPE type, VkBufferView *handle)
{
    struct vkd3d_raw_buffer_view view;

    if (address)
    {
        static int on = -1;
        static long long r_srv, r_srv_un16, r_uav;
        if (on < 0) { const char *e = getenv("XS_BV_PROF"); on = (e && e[0] == '1') ? 1 : 0; }
        if (on)
        {
            if (type == D3D12_ROOT_PARAMETER_TYPE_SRV)
            {
                long long v = __atomic_add_fetch(&r_srv, 1, __ATOMIC_RELAXED);
                if (address & 15) __atomic_add_fetch(&r_srv_un16, 1, __ATOMIC_RELAXED);
                if ((v & 0x3ffff) == 0)
                    ERR("ROOT_BV_PROF srv=%lld un16=%lld uav=%lld\n", r_srv, r_srv_un16, r_uav);
            }
            else if (type == D3D12_ROOT_PARAMETER_TYPE_UAV)
                __atomic_add_fetch(&r_uav, 1, __ATOMIC_RELAXED);
        }
    }
    vkd3d_get_raw_buffer_view(allocator->device, address, type, &view);
    return d3d12_command_allocator_get_raw_buffer_view(allocator, &view, handle);
}

static VkDescriptorPool d3d12_command_allocator_new_mesh_batch_pool(struct d3d12_command_allocator *allocator)
{
    const VkDescriptorPoolSize size = {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 16 * (WINE_D3D12_MESH_BATCH_VIEW_COUNT + 1)};
    const VkDescriptorPoolCreateInfo info = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL,
        VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, 16, 1, &size};
    const struct d3d12_device *device = allocator->device;
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkDescriptorPool pool;

    if (VK_CALL(vkCreateDescriptorPool(device->vk_device, &info, NULL, &pool)) < 0)
        return VK_NULL_HANDLE;
    if (!vkd3d_vk_descriptor_pool_array_push(&allocator->mesh_batch_pools, size.descriptorCount, pool))
    {
        VK_CALL(vkDestroyDescriptorPool(device->vk_device, pool, NULL));
        return VK_NULL_HANDLE;
    }
    return pool;
}

static HRESULT d3d12_command_list_get_mesh_batch_view(struct d3d12_command_list *list,
        UINT64 va, UINT *base, VkBufferView *view)
{
    struct d3d12_device *device = list->device;
    struct d3d12_resource *resource;
    UINT64 offset;

    if (va)
    {
        resource = vkd3d_gpu_va_allocator_dereference(&device->gpu_va_allocator, va);
        if (!resource || !d3d12_resource_is_buffer(resource)) return E_INVALIDARG;
        offset = va - resource->gpu_address;
        if (offset >= resource->desc.Width || resource->desc.Width - offset < 4
                || !vkd3d_supports_raw_buffer_srv_range((ID3D12Device *)&device->ID3D12Device9_iface,
                resource->buffer_offset + offset, 4)) return E_INVALIDARG;
        if (base && !(offset & 3) && offset / 4 <= (UINT32_MAX >> WINE_D3D12_MESH_BATCH_VIEW_BITS))
        {
            struct vkd3d_raw_buffer_view whole = {0};

            whole.buffer = resource->u.vk_buffer;
            whole.offset = resource->buffer_offset;
            whole.range = resource->desc.Width & ~(UINT64)3;
            whole.serial = d3d12_resource_get_buffer_view_serial(resource);
            /* A whole-resource view preserves the original tail exactly.
             * A resource too large for it keeps the view at the guest root. */
            if (whole.range / 4 <= INT32_MAX && vkd3d_supports_raw_buffer_srv_range(
                    (ID3D12Device *)&device->ID3D12Device9_iface,
                    whole.offset, whole.range)
                    && d3d12_command_allocator_get_raw_buffer_view(list->allocator, &whole, view))
            {
                *base = offset / 4;
                return S_OK;
            }
        }
    }
    if (!d3d12_command_allocator_get_root_buffer_view(list->allocator, va, D3D12_ROOT_PARAMETER_TYPE_SRV, view))
        return E_FAIL;
    return S_OK;
}

static void d3d12_command_list_publish_mesh_batch(struct d3d12_command_list *list)
{
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    VkWriteDescriptorSet writes[1 + WINE_D3D12_MESH_BATCH_VIEW_COUNT / 2];
    VkDescriptorSet set = list->mesh_batch.set;
    uint64_t views = list->mesh_batch.populated_views;
    unsigned int count = 1, index = 0, start;

    writes[0] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 1, 0, 1,
            VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, NULL, NULL, &list->mesh_batch.records};
    while (views)
    {
        for (; !(views & 1); views >>= 1)
            ++index;
        start = index;
        for (; views & 1; views >>= 1)
            ++index;
        writes[count++] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0,
                start, index - start, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, NULL, NULL,
                &list->mesh_batch.views[start]};
    }

    /* Update-after-bind descriptors are published before this list can execute. */
    VK_CALL(vkUpdateDescriptorSets(list->device->vk_device, count, writes, 0, NULL));
    TRACE("Published mesh batch %#"PRIx64" with %u views in %u SRV ranges.\n",
            (uint64_t)set, (unsigned int)__builtin_popcountll(list->mesh_batch.populated_views), count - 1);
    list->mesh_batch.set = VK_NULL_HANDLE;
}

HRESULT vkd3d_bind_mesh_batch(ID3D12GraphicsCommandList *iface, UINT64 records_va, UINT64 *batch)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6((ID3D12GraphicsCommandList6 *)iface);
    struct vkd3d_pipeline_bindings *bindings = &list->pipeline_bindings[VKD3D_PIPELINE_BIND_POINT_GRAPHICS];
    const struct d3d12_root_signature *root = bindings->root_signature;
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    VkDescriptorSetAllocateInfo alloc = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    VkDescriptorSet set;
    VkBufferView records;
    VkResult vr;
    HRESULT hr;

    if (!batch) return E_POINTER;
    *batch = 0;
    if (!list->is_recording || !list->allocator || !root || !root->mesh_batch_layout || !records_va)
        return E_INVALIDARG;
    if (FAILED(hr = d3d12_command_list_get_mesh_batch_view(list, records_va, NULL, &records))) return hr;
    alloc.descriptorSetCount = 1;
    alloc.pSetLayouts = &root->mesh_batch_layout;
    if ((alloc.descriptorPool = list->allocator->mesh_batch_pool))
        vr = VK_CALL(vkAllocateDescriptorSets(list->device->vk_device, &alloc, &set));
    else
        vr = VK_ERROR_OUT_OF_POOL_MEMORY;
    if (vr == VK_ERROR_OUT_OF_POOL_MEMORY || vr == VK_ERROR_FRAGMENTED_POOL)
    {
        if (!(alloc.descriptorPool = d3d12_command_allocator_new_mesh_batch_pool(list->allocator)))
            return E_OUTOFMEMORY;
        list->allocator->mesh_batch_pool = alloc.descriptorPool;
        vr = VK_CALL(vkAllocateDescriptorSets(list->device->vk_device, &alloc, &set));
    }
    if (vr < 0) return hresult_from_vk_result(vr);
    if (list->mesh_batch.set)
        d3d12_command_list_publish_mesh_batch(list);
    VK_CALL(vkCmdBindDescriptorSets(list->vk_command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
            root->vk_pipeline_layout, root->mesh_batch_set_index, 1, &set, 0, NULL));
    list->mesh_batch.set = set;
    list->mesh_batch.records = records;
    list->mesh_batch.populated_views = 0;
    *batch = (UINT64)set;
    return S_OK;
}

HRESULT vkd3d_set_mesh_batch_view(ID3D12GraphicsCommandList *iface, UINT64 batch, UINT index, UINT64 va)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6((ID3D12GraphicsCommandList6 *)iface);
    VkBufferView view;
    HRESULT hr;

    if (!list->is_recording || !list->allocator || !batch || list->mesh_batch.set != (VkDescriptorSet)batch
            || index >= WINE_D3D12_MESH_BATCH_VIEW_COUNT)
        return E_INVALIDARG;
    if (FAILED(hr = d3d12_command_list_get_mesh_batch_view(list, va, NULL, &view))) return hr;
    list->mesh_batch.views[index] = view;
    list->mesh_batch.populated_views |= UINT64_C(1) << index;
    return S_OK;
}

HRESULT vkd3d_add_mesh_batch_view(ID3D12GraphicsCommandList *iface, UINT64 batch, UINT64 va, UINT *record)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6((ID3D12GraphicsCommandList6 *)iface);
    uint64_t populated = list->mesh_batch.populated_views, remaining;
    UINT base = 0, index;
    VkBufferView view;
    HRESULT hr;

    if (!list->is_recording || !list->allocator || !batch || list->mesh_batch.set != (VkDescriptorSet)batch || !record)
        return E_INVALIDARG;
    if (FAILED(hr = d3d12_command_list_get_mesh_batch_view(list, va, &base, &view))) return hr;
    for (remaining = populated; remaining; remaining &= remaining - 1)
    {
        index = __builtin_ctzll(remaining);
        if (list->mesh_batch.views[index] == view)
        {
            *record = (base << WINE_D3D12_MESH_BATCH_VIEW_BITS) | index;
            return S_OK;
        }
    }
    if (populated == UINT64_MAX) return E_OUTOFMEMORY;
    index = __builtin_ctzll(~populated);
    list->mesh_batch.views[index] = view;
    list->mesh_batch.populated_views = populated | (UINT64_C(1) << index);
    *record = (base << WINE_D3D12_MESH_BATCH_VIEW_BITS) | index;
    return S_OK;
}

static void d3d12_command_list_set_root_descriptor(struct d3d12_command_list *list,
        enum vkd3d_pipeline_bind_point bind_point, unsigned int index, D3D12_GPU_VIRTUAL_ADDRESS gpu_address)
{
    struct vkd3d_pipeline_bindings *bindings = &list->pipeline_bindings[bind_point];
    const struct d3d12_root_signature *root_signature = bindings->root_signature;
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    const struct vkd3d_vulkan_info *vk_info = &list->device->vk_info;
    const struct d3d12_root_parameter *root_parameter;
    struct VkWriteDescriptorSet descriptor_write;
    VkDevice vk_device = list->device->vk_device;
    VkBufferView vk_buffer_view;

    root_parameter = root_signature_get_root_descriptor(root_signature, index);
    VKD3D_ASSERT(root_parameter->parameter_type != D3D12_ROOT_PARAMETER_TYPE_CBV);

    if ((root_parameter->parameter_type == D3D12_ROOT_PARAMETER_TYPE_SRV
                || root_parameter->parameter_type == D3D12_ROOT_PARAMETER_TYPE_UAV)
            && root_signature->ssbo_root_srv)
    {
        bool is_uav = (root_parameter->parameter_type == D3D12_ROOT_PARAMETER_TYPE_UAV);
        uint32_t bias = 0;
        struct VkDescriptorBufferInfo buffer_info;
        struct d3d12_resource *resource = gpu_address ? vkd3d_gpu_va_allocator_dereference(
                &list->device->gpu_va_allocator, gpu_address) : NULL;

        if (resource)
        {
            VkDeviceSize offset = gpu_address - resource->gpu_address;
            VkDeviceSize remaining = resource->desc.Width > offset ? resource->desc.Width - offset : 0;

            if (remaining >= 4)
            {
                buffer_info.buffer = resource->u.vk_buffer;
                buffer_info.offset = resource->buffer_offset + offset;
                /* The buffer binding must be aligned, but a root ByteAddressBuffer
                 * can start at any dword. Include the prefix in the bound range. */
                bias = buffer_info.offset & (vk_info->device_limits.minStorageBufferOffsetAlignment - 1);
                buffer_info.offset -= bias;
                buffer_info.range = min(remaining + bias, vk_info->device_limits.maxStorageBufferRange);
                bias /= sizeof(uint32_t);
            }
            else
            {
                buffer_info.buffer = (!is_uav && vk_info->EXT_robustness2)
                        ? VK_NULL_HANDLE : list->device->null_resources.vk_storage_buffer;
                buffer_info.offset = 0;
                buffer_info.range = VK_WHOLE_SIZE;
            }
        }
        else
        {
            buffer_info.buffer = (!is_uav && vk_info->EXT_robustness2)
                    ? VK_NULL_HANDLE : list->device->null_resources.vk_storage_buffer;
            buffer_info.offset = 0;
            buffer_info.range = VK_WHOLE_SIZE;
        }

        /* An aligned or null rebind must also clear the preceding displacement. */
        bindings->root_bias[root_parameter->u.descriptor.binding] = bias;

        if (vk_info->KHR_push_descriptor)
        {
            vk_write_descriptor_set_from_root_descriptor(&descriptor_write, root_parameter, NULL, NULL, &buffer_info);
            VK_CALL(vkCmdPushDescriptorSetKHR(list->vk_command_buffer, bindings->vk_bind_point,
                    root_signature->vk_pipeline_layout, 0, 1, &descriptor_write));
        }
        else
        {
            d3d12_command_list_prepare_descriptors(list, bind_point);
            vk_write_descriptor_set_from_root_descriptor(&descriptor_write,
                    root_parameter, bindings->descriptor_sets, NULL, &buffer_info);
            VK_CALL(vkUpdateDescriptorSets(vk_device, 1, &descriptor_write, 0, NULL));

            VKD3D_ASSERT(index < ARRAY_SIZE(bindings->push_descriptors));
            bindings->push_descriptors[index].u.cbv.vk_buffer = buffer_info.buffer;
            bindings->push_descriptors[index].u.cbv.offset = buffer_info.offset;
            bindings->push_descriptors[index].u.cbv.range = buffer_info.range;
            bindings->push_descriptor_dirty_mask |= 1u << index;
            bindings->push_descriptor_active_mask |= 1u << index;
        }
        return;
    }

    if (!d3d12_command_allocator_get_root_buffer_view(list->allocator, gpu_address,
            root_parameter->parameter_type, &vk_buffer_view))
    {
        /* Returning with the previous descriptor still bound would let later
         * commands read or write an unrelated resource. */
        d3d12_command_list_mark_as_invalid(list, "Failed to bind root buffer %u at %#"PRIx64".",
                index, gpu_address);
        return;
    }

    if (vk_info->KHR_push_descriptor)
    {
        vk_write_descriptor_set_from_root_descriptor(&descriptor_write, root_parameter, NULL, &vk_buffer_view, NULL);
        VK_CALL(vkCmdPushDescriptorSetKHR(list->vk_command_buffer, bindings->vk_bind_point,
                root_signature->vk_pipeline_layout, 0, 1, &descriptor_write));
    }
    else
    {
        d3d12_command_list_prepare_descriptors(list, bind_point);
        vk_write_descriptor_set_from_root_descriptor(&descriptor_write,
                root_parameter, bindings->descriptor_sets, &vk_buffer_view,  NULL);
        VK_CALL(vkUpdateDescriptorSets(list->device->vk_device, 1, &descriptor_write, 0, NULL));

        VKD3D_ASSERT(index < ARRAY_SIZE(bindings->push_descriptors));
        bindings->push_descriptors[index].u.vk_buffer_view = vk_buffer_view;
        bindings->push_descriptor_dirty_mask |= 1u << index;
        bindings->push_descriptor_active_mask |= 1u << index;
    }
}

static void STDMETHODCALLTYPE d3d12_command_list_SetComputeRootShaderResourceView(
        ID3D12GraphicsCommandList6 *iface, UINT root_parameter_index, D3D12_GPU_VIRTUAL_ADDRESS address)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, root_parameter_index %u, address %#"PRIx64".\n",
            iface, root_parameter_index, address);

    d3d12_command_list_set_root_descriptor(list, VKD3D_PIPELINE_BIND_POINT_COMPUTE,
            root_parameter_index, address);
}

static void STDMETHODCALLTYPE d3d12_command_list_SetGraphicsRootShaderResourceView(
        ID3D12GraphicsCommandList6 *iface, UINT root_parameter_index, D3D12_GPU_VIRTUAL_ADDRESS address)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, root_parameter_index %u, address %#"PRIx64".\n",
            iface, root_parameter_index, address);

    d3d12_command_list_set_root_descriptor(list, VKD3D_PIPELINE_BIND_POINT_GRAPHICS,
            root_parameter_index, address);
}

static void STDMETHODCALLTYPE d3d12_command_list_SetComputeRootUnorderedAccessView(
        ID3D12GraphicsCommandList6 *iface, UINT root_parameter_index, D3D12_GPU_VIRTUAL_ADDRESS address)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, root_parameter_index %u, address %#"PRIx64".\n",
            iface, root_parameter_index, address);

    d3d12_command_list_set_root_descriptor(list, VKD3D_PIPELINE_BIND_POINT_COMPUTE,
            root_parameter_index, address);
}

static void STDMETHODCALLTYPE d3d12_command_list_SetGraphicsRootUnorderedAccessView(
        ID3D12GraphicsCommandList6 *iface, UINT root_parameter_index, D3D12_GPU_VIRTUAL_ADDRESS address)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    TRACE("iface %p, root_parameter_index %u, address %#"PRIx64".\n",
            iface, root_parameter_index, address);

    d3d12_command_list_set_root_descriptor(list, VKD3D_PIPELINE_BIND_POINT_GRAPHICS,
            root_parameter_index, address);
}

static void STDMETHODCALLTYPE d3d12_command_list_IASetIndexBuffer(ID3D12GraphicsCommandList6 *iface,
        const D3D12_INDEX_BUFFER_VIEW *view)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    const struct vkd3d_vk_device_procs *vk_procs;
    struct d3d12_resource *resource;
    enum VkIndexType index_type;

    TRACE("iface %p, view %p.\n", iface, view);

    if (!view)
    {
        WARN("Ignoring NULL index buffer view.\n");
        return;
    }
    if (!view->BufferLocation)
    {
        WARN("Ignoring index buffer location 0.\n");
        return;
    }

    vk_procs = &list->device->vk_procs;

    switch (view->Format)
    {
        case DXGI_FORMAT_R16_UINT:
            index_type = VK_INDEX_TYPE_UINT16;
            break;
        case DXGI_FORMAT_R32_UINT:
            index_type = VK_INDEX_TYPE_UINT32;
            break;
        default:
            WARN("Invalid index format %#x.\n", view->Format);
            return;
    }

    list->index_buffer_format = view->Format;

    resource = vkd3d_gpu_va_allocator_dereference(&list->device->gpu_va_allocator, view->BufferLocation);
    if (!resource)
    {
        WARN("Invalid index buffer GPU VA %#"PRIx64".\n", view->BufferLocation);
        return;
    }
    VK_CALL(vkCmdBindIndexBuffer(list->vk_command_buffer, resource->u.vk_buffer,
            resource->buffer_offset + view->BufferLocation - resource->gpu_address, index_type));
}

static void STDMETHODCALLTYPE d3d12_command_list_IASetVertexBuffers(ID3D12GraphicsCommandList6 *iface,
        UINT start_slot, UINT view_count, const D3D12_VERTEX_BUFFER_VIEW *views)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    const struct vkd3d_null_resources *null_resources;
    struct vkd3d_gpu_va_allocator *gpu_va_allocator;
    VkDeviceSize offsets[ARRAY_SIZE(list->strides)];
    VkDeviceSize vk_strides[ARRAY_SIZE(list->strides)];
    const struct vkd3d_vk_device_procs *vk_procs;
    VkBuffer buffers[ARRAY_SIZE(list->strides)];
    struct d3d12_device *device = list->device;
    unsigned int i, stride, max_view_count;
    struct d3d12_resource *resource;
    bool use_dynamic_stride;
    bool invalidate = false;

    TRACE("iface %p, start_slot %u, view_count %u, views %p.\n", iface, start_slot, view_count, views);

    vk_procs = &device->vk_procs;
    null_resources = &device->null_resources;
    gpu_va_allocator = &device->gpu_va_allocator;
    use_dynamic_stride = device->vk_info.EXT_extended_dynamic_state && vk_procs->vkCmdBindVertexBuffers2EXT;

    if (!vkd3d_bound_range(start_slot, view_count, ARRAY_SIZE(list->strides)))
    {
        WARN("Invalid start slot %u / view count %u.\n", start_slot, view_count);
        return;
    }

    max_view_count = device->vk_info.device_limits.maxVertexInputBindings;
    if (start_slot < max_view_count)
        max_view_count -= start_slot;
    else
        max_view_count = 0;

    /* Although simply skipping unsupported binding slots isn't especially
     * likely to work well in the general case, applications sometimes
     * explicitly set all 32 vertex buffer bindings slots supported by
     * Direct3D 12, with unused slots set to NULL. "Spider-Man Remastered" is
     * an example of such an application. */
    if (view_count > max_view_count)
    {
        for (i = max_view_count; i < view_count; ++i)
        {
            if (views && views[i].BufferLocation)
                WARN("Ignoring unsupported vertex buffer slot %u.\n", start_slot + i);
        }
        view_count = max_view_count;
    }

    for (i = 0; i < view_count; ++i)
    {
        if (views && views[i].BufferLocation)
        {
            resource = vkd3d_gpu_va_allocator_dereference(gpu_va_allocator, views[i].BufferLocation);
            if (resource)
            {
                buffers[i] = resource->u.vk_buffer;
                offsets[i] = resource->buffer_offset + views[i].BufferLocation - resource->gpu_address;
                stride = views[i].StrideInBytes;
            }
            else
            {
                WARN("Invalid vertex buffer GPU VA %#"PRIx64".\n", views[i].BufferLocation);
                buffers[i] = null_resources->vk_buffer;
                offsets[i] = 0;
                stride = 0;
            }
        }
        else
        {
            buffers[i] = null_resources->vk_buffer;
            offsets[i] = 0;
            stride = 0;
        }

        if (!use_dynamic_stride)
            invalidate |= list->strides[start_slot + i] != stride;
        list->strides[start_slot + i] = stride;
        vk_strides[i] = stride;
    }

    if (view_count)
    {
        if (use_dynamic_stride)
            VK_CALL(vkCmdBindVertexBuffers2EXT(list->vk_command_buffer, start_slot, view_count,
                    buffers, offsets, NULL, vk_strides));
        else
            VK_CALL(vkCmdBindVertexBuffers(list->vk_command_buffer, start_slot, view_count, buffers, offsets));
    }

    if (invalidate)
        list->graphics_pipeline_state = NULL;
}

static void STDMETHODCALLTYPE d3d12_command_list_SOSetTargets(ID3D12GraphicsCommandList6 *iface,
        UINT start_slot, UINT view_count, const D3D12_STREAM_OUTPUT_BUFFER_VIEW *views)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    VkDeviceSize offsets[ARRAY_SIZE(list->so_counter_buffers)];
    VkDeviceSize sizes[ARRAY_SIZE(list->so_counter_buffers)];
    VkBuffer buffers[ARRAY_SIZE(list->so_counter_buffers)];
    struct vkd3d_gpu_va_allocator *gpu_va_allocator;
    const struct vkd3d_vk_device_procs *vk_procs;
    struct d3d12_resource *resource;
    unsigned int i, first, count;

    TRACE("iface %p, start_slot %u, view_count %u, views %p.\n", iface, start_slot, view_count, views);

    d3d12_command_list_end_current_render_pass(list);

    if (!list->device->vk_info.EXT_transform_feedback)
    {
        FIXME("Transform feedback is not supported by Vulkan implementation.\n");
        return;
    }

    if (!vkd3d_bound_range(start_slot, view_count, ARRAY_SIZE(buffers)))
    {
        WARN("Invalid start slot %u / view count %u.\n", start_slot, view_count);
        return;
    }

    vk_procs = &list->device->vk_procs;
    gpu_va_allocator = &list->device->gpu_va_allocator;

    count = 0;
    first = start_slot;
    for (i = 0; i < view_count; ++i)
    {
        if (views[i].BufferLocation && views[i].SizeInBytes)
        {
            resource = vkd3d_gpu_va_allocator_dereference(gpu_va_allocator, views[i].BufferLocation);
            buffers[count] = resource->u.vk_buffer;
            offsets[count] = resource->buffer_offset + views[i].BufferLocation - resource->gpu_address;
            sizes[count] = views[i].SizeInBytes;

            resource = vkd3d_gpu_va_allocator_dereference(gpu_va_allocator, views[i].BufferFilledSizeLocation);
            list->so_counter_buffers[start_slot + i] = resource->u.vk_buffer;
            list->so_counter_buffer_offsets[start_slot + i] = resource->buffer_offset
                    + views[i].BufferFilledSizeLocation - resource->gpu_address;
            ++count;
        }
        else
        {
            if (count)
                VK_CALL(vkCmdBindTransformFeedbackBuffersEXT(list->vk_command_buffer, first, count, buffers, offsets, sizes));
            count = 0;
            first = start_slot + i + 1;

            list->so_counter_buffers[start_slot + i] = VK_NULL_HANDLE;
            list->so_counter_buffer_offsets[start_slot + i] = 0;

            WARN("Trying to unbind transform feedback buffer %u. Ignoring.\n", start_slot + i);
        }
    }

    if (count)
        VK_CALL(vkCmdBindTransformFeedbackBuffersEXT(list->vk_command_buffer, first, count, buffers, offsets, sizes));
}

static void STDMETHODCALLTYPE d3d12_command_list_OMSetRenderTargets(ID3D12GraphicsCommandList6 *iface,
        UINT render_target_descriptor_count, const D3D12_CPU_DESCRIPTOR_HANDLE *render_target_descriptors,
        BOOL single_descriptor_handle, const D3D12_CPU_DESCRIPTOR_HANDLE *depth_stencil_descriptor)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    const struct d3d12_rtv_desc *rtv_desc;
    const struct d3d12_dsv_desc *dsv_desc;
    VkImageView prev_rtvs[ARRAY_SIZE(list->rtvs)];
    VkImageView prev_dsv;
    VkFormat prev_dsv_format;
    uint8_t prev_dsv_layout_mode;
    uint32_t prev_fb_width, prev_fb_height, prev_fb_layer_count;
    struct vkd3d_view *view;
    unsigned int i;

    TRACE("iface %p, render_target_descriptor_count %u, render_target_descriptors %p, "
            "single_descriptor_handle %#x, depth_stencil_descriptor %p.\n",
            iface, render_target_descriptor_count, render_target_descriptors,
            single_descriptor_handle, depth_stencil_descriptor);

    if (render_target_descriptor_count > ARRAY_SIZE(list->rtvs))
    {
        WARN("Descriptor count %u > %zu, ignoring extra descriptors.\n",
                render_target_descriptor_count, ARRAY_SIZE(list->rtvs));
        render_target_descriptor_count = ARRAY_SIZE(list->rtvs);
    }

    memcpy(prev_rtvs, list->rtvs, sizeof(prev_rtvs));
    prev_dsv = list->dsv;
    prev_dsv_format = list->dsv_format;
    prev_dsv_layout_mode = list->dsv_layout_mode;
    prev_fb_width = list->fb_width;
    prev_fb_height = list->fb_height;
    prev_fb_layer_count = list->fb_layer_count;

    list->fb_width = 0;
    list->fb_height = 0;
    list->fb_layer_count = 0;
    for (i = 0; i < render_target_descriptor_count; ++i)
    {
        if (single_descriptor_handle)
        {
            if ((rtv_desc = d3d12_rtv_desc_from_cpu_handle(*render_target_descriptors)))
                rtv_desc += i;
        }
        else
        {
            rtv_desc = d3d12_rtv_desc_from_cpu_handle(render_target_descriptors[i]);
        }

        if (!rtv_desc || !rtv_desc->resource)
        {
            WARN("RTV descriptor %u is not initialized.\n", i);
            list->rtvs[i] = VK_NULL_HANDLE;
            list->rtv_resources[i] = NULL;
            continue;
        }

        d3d12_command_list_track_resource_usage(list, rtv_desc->resource);

        /* In D3D12 CPU descriptors are consumed when a command is recorded. */
        view = rtv_desc->view;
        if (!d3d12_command_allocator_add_view(list->allocator, view))
        {
            WARN("Failed to add view.\n");
        }

        list->rtvs[i] = view->v.u.vk_image_view;
        list->rtv_resources[i] = rtv_desc->resource;
        list->fb_width = max(list->fb_width, rtv_desc->width);
        list->fb_height = max(list->fb_height, rtv_desc->height);
        list->fb_layer_count = max(list->fb_layer_count, rtv_desc->layer_count);
    }
    for (; i < ARRAY_SIZE(list->rtvs); ++i)
    {
        list->rtvs[i] = VK_NULL_HANDLE;
        list->rtv_resources[i] = NULL;
    }

    list->dsv = VK_NULL_HANDLE;
    list->dsv_resource = NULL;
    list->dsv_format = VK_FORMAT_UNDEFINED;
    list->dsv_layout_mode = 0;
    if (depth_stencil_descriptor)
    {
        if ((dsv_desc = d3d12_dsv_desc_from_cpu_handle(*depth_stencil_descriptor))
                && dsv_desc->resource)
        {
            d3d12_command_list_track_resource_usage(list, dsv_desc->resource);

            /* In D3D12 CPU descriptors are consumed when a command is recorded. */
            view = dsv_desc->view;
            if (!d3d12_command_allocator_add_view(list->allocator, view))
            {
                WARN("Failed to add view.\n");
                list->dsv = VK_NULL_HANDLE;
                list->dsv_resource = NULL;
            }

            list->dsv = view->v.u.vk_image_view;
            list->dsv_resource = dsv_desc->resource;
            list->fb_width = max(list->fb_width, dsv_desc->width);
            list->fb_height = max(list->fb_height, dsv_desc->height);
            list->fb_layer_count = max(list->fb_layer_count, dsv_desc->layer_count);
            list->dsv_format = dsv_desc->format->vk_format;
            if (dsv_desc->flags)
            {
                bool has_stencil = !!(dsv_desc->format->vk_aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT);
                bool ro_d = !!(dsv_desc->flags & D3D12_DSV_FLAG_READ_ONLY_DEPTH);
                bool ro_s = !has_stencil || !!(dsv_desc->flags & D3D12_DSV_FLAG_READ_ONLY_STENCIL);
                if (ro_d && ro_s)
                    list->dsv_layout_mode = 1;
                else if (ro_d)
                    list->dsv_layout_mode = 2;
                else if (ro_s && has_stencil)
                    list->dsv_layout_mode = 3;
            }
        }
        else
        {
            WARN("DSV descriptor is not initialized.\n");
        }
    }

    if (prev_dsv_format != list->dsv_format || prev_dsv_layout_mode != list->dsv_layout_mode)
        list->graphics_pipeline_state = NULL;

    if (prev_dsv != list->dsv || prev_dsv_format != list->dsv_format
            || prev_fb_width != list->fb_width || prev_fb_height != list->fb_height
            || prev_fb_layer_count != list->fb_layer_count
            || memcmp(prev_rtvs, list->rtvs, sizeof(prev_rtvs)))
    {
        d3d12_command_list_invalidate_current_framebuffer(list);
        d3d12_command_list_invalidate_current_render_pass(list);
    }
}

static VkRenderPass d3d12_device_get_clear_render_pass(struct d3d12_device *device,
        const struct VkAttachmentDescription *attachment_desc,
        const struct VkAttachmentReference *color_reference,
        const struct VkAttachmentReference *ds_reference)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    struct VkSubpassDescription sub_pass_desc;
    struct VkRenderPassCreateInfo pass_desc;
    VkRenderPass vk_render_pass = VK_NULL_HANDLE;
    bool is_depth = (ds_reference != NULL);
    unsigned int i, free_slot = VKD3D_CLEAR_RP_CACHE_SIZE;
    VkResult vr;

    if (device->clear_rp_cache)
    {
        vkd3d_mutex_lock(&device->fb_cache_mutex);
        for (i = 0; i < VKD3D_CLEAR_RP_CACHE_SIZE; ++i)
        {
            const struct vkd3d_clear_rp_entry *e = &device->clear_rp_cache[i];
            if (!e->render_pass)
            {
                if (free_slot == VKD3D_CLEAR_RP_CACHE_SIZE) free_slot = i;
                continue;
            }
            if (e->format == attachment_desc->format
                    && e->samples == attachment_desc->samples
                    && e->load_op == attachment_desc->loadOp
                    && e->store_op == attachment_desc->storeOp
                    && e->stencil_load_op == attachment_desc->stencilLoadOp
                    && e->stencil_store_op == attachment_desc->stencilStoreOp
                    && e->layout == attachment_desc->initialLayout
                    && e->is_depth == is_depth)
            {
                vk_render_pass = e->render_pass;
                vkd3d_mutex_unlock(&device->fb_cache_mutex);
                return vk_render_pass;
            }
        }
        vkd3d_mutex_unlock(&device->fb_cache_mutex);
    }

    sub_pass_desc.flags = 0;
    sub_pass_desc.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub_pass_desc.inputAttachmentCount = 0;
    sub_pass_desc.pInputAttachments = NULL;
    sub_pass_desc.colorAttachmentCount = !!color_reference;
    sub_pass_desc.pColorAttachments = color_reference;
    sub_pass_desc.pResolveAttachments = NULL;
    sub_pass_desc.pDepthStencilAttachment = ds_reference;
    sub_pass_desc.preserveAttachmentCount = 0;
    sub_pass_desc.pPreserveAttachments = NULL;

    pass_desc.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    pass_desc.pNext = NULL;
    pass_desc.flags = 0;
    pass_desc.attachmentCount = 1;
    pass_desc.pAttachments = attachment_desc;
    pass_desc.subpassCount = 1;
    pass_desc.pSubpasses = &sub_pass_desc;
    pass_desc.dependencyCount = 0;
    pass_desc.pDependencies = NULL;
    if ((vr = VK_CALL(vkCreateRenderPass(device->vk_device, &pass_desc, NULL, &vk_render_pass))) < 0)
    {
        WARN("Failed to create Vulkan render pass, vr %d.\n", vr);
        return VK_NULL_HANDLE;
    }

    if (device->clear_rp_cache)
    {
        vkd3d_mutex_lock(&device->fb_cache_mutex);
        free_slot = VKD3D_CLEAR_RP_CACHE_SIZE;
        for (i = 0; i < VKD3D_CLEAR_RP_CACHE_SIZE; ++i)
        {
            struct vkd3d_clear_rp_entry *e = &device->clear_rp_cache[i];
            if (!e->render_pass)
            {
                if (free_slot == VKD3D_CLEAR_RP_CACHE_SIZE) free_slot = i;
                continue;
            }
            if (e->format == attachment_desc->format
                    && e->samples == attachment_desc->samples
                    && e->load_op == attachment_desc->loadOp
                    && e->store_op == attachment_desc->storeOp
                    && e->stencil_load_op == attachment_desc->stencilLoadOp
                    && e->stencil_store_op == attachment_desc->stencilStoreOp
                    && e->layout == attachment_desc->initialLayout
                    && e->is_depth == is_depth)
            {
                VkRenderPass existing = e->render_pass;
                vkd3d_mutex_unlock(&device->fb_cache_mutex);
                VK_CALL(vkDestroyRenderPass(device->vk_device, vk_render_pass, NULL));
                return existing;
            }
        }
        if (free_slot < VKD3D_CLEAR_RP_CACHE_SIZE)
        {
            struct vkd3d_clear_rp_entry *e = &device->clear_rp_cache[free_slot];
            e->format = attachment_desc->format;
            e->samples = attachment_desc->samples;
            e->load_op = attachment_desc->loadOp;
            e->store_op = attachment_desc->storeOp;
            e->stencil_load_op = attachment_desc->stencilLoadOp;
            e->stencil_store_op = attachment_desc->stencilStoreOp;
            e->layout = attachment_desc->initialLayout;
            e->is_depth = is_depth;
            e->render_pass = vk_render_pass;
            vkd3d_mutex_unlock(&device->fb_cache_mutex);
            return vk_render_pass;
        }
        vkd3d_mutex_unlock(&device->fb_cache_mutex);
    }
    return vk_render_pass;
}

static void d3d12_command_list_clear(struct d3d12_command_list *list,
        const struct VkAttachmentDescription *attachment_desc,
        const struct VkAttachmentReference *color_reference, const struct VkAttachmentReference *ds_reference,
        struct vkd3d_view *view, size_t width, size_t height, unsigned int layer_count,
        const union VkClearValue *clear_value, unsigned int rect_count, const D3D12_RECT *rects)
{
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    struct VkRenderPassBeginInfo begin_desc;
    VkFramebuffer vk_framebuffer;
    VkRenderPass vk_render_pass;
    D3D12_RECT full_rect;
    unsigned int i;

    if (!rect_count)
    {
        full_rect.top = 0;
        full_rect.left = 0;
        full_rect.bottom = height;
        full_rect.right = width;

        rect_count = 1;
        rects = &full_rect;
    }

    vk_render_pass = d3d12_device_get_clear_render_pass(list->device,
            attachment_desc, color_reference, ds_reference);
    if (vk_render_pass == VK_NULL_HANDLE)
        return;

    if (!d3d12_command_allocator_add_view(list->allocator, view))
    {
        WARN("Failed to add view.\n");
    }

    vk_framebuffer = d3d12_command_list_get_cached_framebuffer(list,
            vk_render_pass, &view->v.u.vk_image_view, 1,
            (uint32_t)width, (uint32_t)height, layer_count);
    if (vk_framebuffer == VK_NULL_HANDLE)
        return;

    begin_desc.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    begin_desc.pNext = NULL;
    begin_desc.renderPass = vk_render_pass;
    begin_desc.framebuffer = vk_framebuffer;
    begin_desc.clearValueCount = 1;
    begin_desc.pClearValues = clear_value;

    for (i = 0; i < rect_count; ++i)
    {
        begin_desc.renderArea.offset.x = rects[i].left;
        begin_desc.renderArea.offset.y = rects[i].top;
        begin_desc.renderArea.extent.width = rects[i].right - rects[i].left;
        begin_desc.renderArea.extent.height = rects[i].bottom - rects[i].top;
        VK_CALL(vkCmdBeginRenderPass(list->vk_command_buffer, &begin_desc, VK_SUBPASS_CONTENTS_INLINE));
        VK_CALL(vkCmdEndRenderPass(list->vk_command_buffer));
    }
}

static void STDMETHODCALLTYPE d3d12_command_list_ClearDepthStencilView(ID3D12GraphicsCommandList6 *iface,
        D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS flags, float depth, UINT8 stencil,
        UINT rect_count, const D3D12_RECT *rects)
{
    const union VkClearValue clear_value = {.depthStencil = {depth, stencil}};
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    const struct d3d12_dsv_desc *dsv_desc = d3d12_dsv_desc_from_cpu_handle(dsv);
    struct VkAttachmentDescription attachment_desc;
    struct VkAttachmentReference ds_reference;

    TRACE("iface %p, dsv %s, flags %#x, depth %.8e, stencil 0x%02x, rect_count %u, rects %p.\n",
            iface, debug_cpu_handle(dsv), flags, depth, stencil, rect_count, rects);

    d3d12_command_list_track_resource_usage(list, dsv_desc->resource);

    attachment_desc.flags = 0;
    attachment_desc.format = dsv_desc->format->vk_format;
    attachment_desc.samples = dsv_desc->sample_count;
    if (flags & D3D12_CLEAR_FLAG_DEPTH)
    {
        attachment_desc.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        attachment_desc.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    else
    {
        attachment_desc.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachment_desc.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    }
    if (flags & D3D12_CLEAR_FLAG_STENCIL)
    {
        attachment_desc.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        attachment_desc.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    else
    {
        attachment_desc.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachment_desc.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    }
    attachment_desc.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    attachment_desc.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    ds_reference.attachment = 0;
    ds_reference.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    d3d12_command_list_end_current_render_pass(list);

    if (vkd3d_resource_list_contains(&list->dsv_resources_since_last_barrier, dsv_desc->resource))
        d3d12_command_list_emit_rt_barrier(list, false, true);
    vkd3d_resource_list_append(&list->dsv_resources_since_last_barrier, dsv_desc->resource);

    d3d12_command_list_clear(list, &attachment_desc, NULL, &ds_reference,
            dsv_desc->view, dsv_desc->width, dsv_desc->height, dsv_desc->layer_count,
            &clear_value, rect_count, rects);
}

static void STDMETHODCALLTYPE d3d12_command_list_ClearRenderTargetView(ID3D12GraphicsCommandList6 *iface,
        D3D12_CPU_DESCRIPTOR_HANDLE rtv, const FLOAT color[4], UINT rect_count, const D3D12_RECT *rects)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    const struct d3d12_rtv_desc *rtv_desc = d3d12_rtv_desc_from_cpu_handle(rtv);
    struct VkAttachmentDescription attachment_desc;
    struct VkAttachmentReference color_reference;
    VkClearValue clear_value;
    unsigned int i;

    TRACE("iface %p, rtv %s, color %p, rect_count %u, rects %p.\n",
            iface, debug_cpu_handle(rtv), color, rect_count, rects);

    d3d12_command_list_track_resource_usage(list, rtv_desc->resource);

    attachment_desc.flags = 0;
    attachment_desc.format = rtv_desc->format->vk_format;
    attachment_desc.samples = rtv_desc->sample_count;
    attachment_desc.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment_desc.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment_desc.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment_desc.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment_desc.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment_desc.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    color_reference.attachment = 0;
    color_reference.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    if (rtv_desc->format->type == VKD3D_FORMAT_TYPE_UINT)
    {
        for (i = 0; i < ARRAY_SIZE(clear_value.color.uint32); ++i)
        {
            /* UINT32_MAX rounds up to 2^32 as a float. Clamp before the cast. */
            if (color[i] >= 4294967296.0f)
                clear_value.color.uint32[i] = UINT32_MAX;
            else
                clear_value.color.uint32[i] = color[i] > 0.0f ? (uint32_t)color[i] : 0;
        }
    }
    else if (rtv_desc->format->type == VKD3D_FORMAT_TYPE_SINT)
    {
        clear_value.color.int32[0] = color[0];
        clear_value.color.int32[1] = color[1];
        clear_value.color.int32[2] = color[2];
        clear_value.color.int32[3] = color[3];
    }
    else
    {
        clear_value.color.float32[0] = color[0];
        clear_value.color.float32[1] = color[1];
        clear_value.color.float32[2] = color[2];
        clear_value.color.float32[3] = color[3];
    }

    if (list->current_render_pass != VK_NULL_HANDLE && list->state && !d3d12_pipeline_state_is_compute(list->state)
            && rtv_desc->view && rtv_desc->layer_count == 1 && rect_count <= 8)
    {
        const struct d3d12_graphics_pipeline_state *gfx = &list->state->u.graphics;
        unsigned int ai, color_idx = 0;
        for (ai = 0; ai < gfx->rt_count; ++ai)
        {
            if (gfx->null_attachment_mask & (1u << ai))
                continue;
            if (list->rtvs[ai] == rtv_desc->view->v.u.vk_image_view)
            {
                const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
                VkClearAttachment ca = {0};
                VkClearRect cr[8];
                unsigned int ri, n = rect_count ? rect_count : 1;
                ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                ca.colorAttachment = color_idx;
                ca.clearValue = clear_value;
                if (!rect_count)
                {
                    cr[0].rect.offset.x = 0;
                    cr[0].rect.offset.y = 0;
                    cr[0].rect.extent.width = rtv_desc->width;
                    cr[0].rect.extent.height = rtv_desc->height;
                    cr[0].baseArrayLayer = 0;
                    cr[0].layerCount = 1;
                }
                else
                {
                    for (ri = 0; ri < rect_count; ++ri)
                    {
                        cr[ri].rect.offset.x = rects[ri].left;
                        cr[ri].rect.offset.y = rects[ri].top;
                        cr[ri].rect.extent.width = rects[ri].right - rects[ri].left;
                        cr[ri].rect.extent.height = rects[ri].bottom - rects[ri].top;
                        cr[ri].baseArrayLayer = 0;
                        cr[ri].layerCount = 1;
                    }
                }
                VK_WORK(vkCmdClearAttachments, NULL, 1, n, 0, 1, &ca, n, cr);
                return;
            }
            ++color_idx;
        }
    }

    d3d12_command_list_end_current_render_pass(list);

    if (vkd3d_resource_list_contains(&list->rtv_resources_since_last_barrier, rtv_desc->resource))
        d3d12_command_list_emit_rt_barrier(list, true, false);
    vkd3d_resource_list_append(&list->rtv_resources_since_last_barrier, rtv_desc->resource);

    d3d12_command_list_clear(list, &attachment_desc, &color_reference, NULL,
            rtv_desc->view, rtv_desc->width, rtv_desc->height, rtv_desc->layer_count,
            &clear_value, rect_count, rects);
}

struct vkd3d_uav_clear_pipeline
{
    VkDescriptorSetLayout vk_set_layout;
    VkPipelineLayout vk_pipeline_layout;
    VkPipeline vk_pipeline;
    VkExtent3D group_size;
};

static void vkd3d_uav_clear_state_get_buffer_pipeline(const struct vkd3d_uav_clear_state *state,
        enum vkd3d_format_type format_type, struct vkd3d_uav_clear_pipeline *info)
{
    const struct vkd3d_uav_clear_pipelines *pipelines;

    pipelines = format_type == VKD3D_FORMAT_TYPE_UINT ? &state->pipelines_uint : &state->pipelines_float;
    info->vk_set_layout = state->vk_set_layout_buffer;
    info->vk_pipeline_layout = state->vk_pipeline_layout_buffer;
    info->vk_pipeline = pipelines->buffer;
    info->group_size = (VkExtent3D){128, 1, 1};
}

static void vkd3d_uav_clear_state_get_image_pipeline(const struct vkd3d_uav_clear_state *state,
        VkImageViewType image_view_type, enum vkd3d_format_type format_type, struct vkd3d_uav_clear_pipeline *info)
{
    const struct vkd3d_uav_clear_pipelines *pipelines;

    pipelines = format_type == VKD3D_FORMAT_TYPE_UINT ? &state->pipelines_uint : &state->pipelines_float;
    info->vk_set_layout = state->vk_set_layout_image;
    info->vk_pipeline_layout = state->vk_pipeline_layout_image;

    switch (image_view_type)
    {
        case VK_IMAGE_VIEW_TYPE_1D:
            info->vk_pipeline = pipelines->image_1d;
            info->group_size = (VkExtent3D){64, 1, 1};
            break;

        case VK_IMAGE_VIEW_TYPE_1D_ARRAY:
            info->vk_pipeline = pipelines->image_1d_array;
            info->group_size = (VkExtent3D){64, 1, 1};
            break;

        case VK_IMAGE_VIEW_TYPE_2D:
            info->vk_pipeline = pipelines->image_2d;
            info->group_size = (VkExtent3D){8, 8, 1};
            break;

        case VK_IMAGE_VIEW_TYPE_2D_ARRAY:
            info->vk_pipeline = pipelines->image_2d_array;
            info->group_size = (VkExtent3D){8, 8, 1};
            break;

        case VK_IMAGE_VIEW_TYPE_3D:
            info->vk_pipeline = pipelines->image_3d;
            info->group_size = (VkExtent3D){8, 8, 1};
            break;

        default:
            ERR("Unhandled view type %#x.\n", image_view_type);
            info->vk_pipeline = VK_NULL_HANDLE;
            info->group_size = (VkExtent3D){0, 0, 0};
            break;
    }
}

static void d3d12_command_list_clear_uav(struct d3d12_command_list *list,
        struct d3d12_resource *resource, struct vkd3d_view *descriptor, const VkClearColorValue *clear_colour,
        unsigned int rect_count, const D3D12_RECT *rects)
{
    const VkPhysicalDeviceLimits *device_limits = &list->device->vk_info.device_limits;
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    unsigned int i, miplevel_idx, layer_count;
    struct vkd3d_uav_clear_pipeline pipeline;
    struct vkd3d_uav_clear_args clear_args;
    const struct vkd3d_resource_view *view;
    uint32_t count_x, count_y, count_z;
    VkDescriptorImageInfo image_info;
    D3D12_RECT full_rect, curr_rect;
    VkWriteDescriptorSet write_set;

    d3d12_command_list_track_resource_usage(list, resource);
    d3d12_command_list_end_current_render_pass(list);

    d3d12_command_list_invalidate_bindings(list, list->state);
    d3d12_command_list_invalidate_root_parameters(list, VKD3D_PIPELINE_BIND_POINT_COMPUTE);

    if (!d3d12_command_allocator_add_view(list->allocator, descriptor))
        WARN("Failed to add view.\n");
    view = &descriptor->v;

    clear_args.colour = *clear_colour;

    write_set.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write_set.pNext = NULL;
    write_set.dstBinding = 0;
    write_set.dstArrayElement = 0;
    write_set.descriptorCount = 1;

    if (d3d12_resource_is_buffer(resource))
    {
        write_set.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
        write_set.pImageInfo = NULL;
        write_set.pBufferInfo = NULL;
        write_set.pTexelBufferView = &view->u.vk_buffer_view;

        miplevel_idx = 0;
        layer_count = 1;
        vkd3d_uav_clear_state_get_buffer_pipeline(&list->device->uav_clear_state,
                view->format->type, &pipeline);
    }
    else
    {
        image_info.sampler = VK_NULL_HANDLE;
        image_info.imageView = view->u.vk_image_view;
        image_info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

        write_set.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        write_set.pImageInfo = &image_info;
        write_set.pBufferInfo = NULL;
        write_set.pTexelBufferView = NULL;

        miplevel_idx = view->info.texture.miplevel_idx;
        layer_count = view->info.texture.vk_view_type == VK_IMAGE_VIEW_TYPE_3D
                ? d3d12_resource_desc_get_depth(&resource->desc, miplevel_idx)
                : view->info.texture.layer_count;
        vkd3d_uav_clear_state_get_image_pipeline(&list->device->uav_clear_state,
                view->info.texture.vk_view_type, view->format->type, &pipeline);
    }

    if (!(write_set.dstSet = d3d12_command_allocator_allocate_descriptor_set(list->allocator,
            VKD3D_SHADER_DESCRIPTOR_TYPE_UAV, 1, pipeline.vk_set_layout, 0, false)))
    {
        ERR("Failed to allocate descriptor set.\n");
        return;
    }

    VK_CALL(vkUpdateDescriptorSets(list->device->vk_device, 1, &write_set, 0, NULL));

    full_rect.left = 0;
    full_rect.right = d3d12_resource_desc_get_width(&resource->desc, miplevel_idx);
    full_rect.top = 0;
    full_rect.bottom = d3d12_resource_desc_get_height(&resource->desc, miplevel_idx);

    if (!rect_count)
    {
        rects = &full_rect;
        rect_count = 1;
    }

    d3d12_command_list_bind_pipeline(list, VKD3D_PIPELINE_BIND_POINT_COMPUTE, pipeline.vk_pipeline);

    VK_CALL(vkCmdBindDescriptorSets(list->vk_command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE,
            pipeline.vk_pipeline_layout, 0, 1, &write_set.dstSet, 0, NULL));

    for (i = 0; i < rect_count; ++i)
    {
        /* Clamp to the actual resource region and skip empty rectangles. */
        curr_rect.left = max(rects[i].left, full_rect.left);
        curr_rect.top = max(rects[i].top, full_rect.top);
        curr_rect.right = min(rects[i].right, full_rect.right);
        curr_rect.bottom = min(rects[i].bottom, full_rect.bottom);

        if (curr_rect.left >= curr_rect.right || curr_rect.top >= curr_rect.bottom)
            continue;

        clear_args.offset.y = curr_rect.top;
        clear_args.extent.height = curr_rect.bottom - curr_rect.top;

        count_y = vkd3d_compute_workgroup_count(clear_args.extent.height, pipeline.group_size.height);
        count_z = vkd3d_compute_workgroup_count(layer_count, pipeline.group_size.depth);
        if (count_y > device_limits->maxComputeWorkGroupCount[1])
            FIXME("Group Y count %u exceeds max %u.\n", count_y, device_limits->maxComputeWorkGroupCount[1]);
        if (count_z > device_limits->maxComputeWorkGroupCount[2])
            FIXME("Group Z count %u exceeds max %u.\n", count_z, device_limits->maxComputeWorkGroupCount[2]);

        do
        {
            clear_args.offset.x = curr_rect.left;
            clear_args.extent.width = curr_rect.right - curr_rect.left;

            count_x = vkd3d_compute_workgroup_count(clear_args.extent.width, pipeline.group_size.width);
            count_x = min(count_x, device_limits->maxComputeWorkGroupCount[0]);

            VK_CALL(vkCmdPushConstants(list->vk_command_buffer, pipeline.vk_pipeline_layout,
                    VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(clear_args), &clear_args));

            VK_WORK(vkCmdDispatch, NULL, count_x, count_y, count_z, count_x, count_y, count_z);

            curr_rect.left += count_x * pipeline.group_size.width;
        }
        while (curr_rect.right > curr_rect.left);
    }
}

static uint32_t vkd3d_pack_b5_colour(const uint32_t channels[4])
{
    return (channels[2] & 0x1f) | ((channels[1] & 0x1f) << 5)
            | ((channels[0] & 0x1f) << 10) | ((channels[3] & 0x1) << 15);
}

static const struct vkd3d_format *vkd3d_fixup_clear_uav_uint_colour(struct d3d12_device *device,
        DXGI_FORMAT dxgi_format, VkClearColorValue *colour)
{
    switch (dxgi_format)
    {
        case DXGI_FORMAT_R11G11B10_FLOAT:
            colour->uint32[0] = (colour->uint32[0] & 0x7ff)
                    | ((colour->uint32[1] & 0x7ff) << 11)
                    | ((colour->uint32[2] & 0x3ff) << 22);
            return vkd3d_get_format(device, DXGI_FORMAT_R32_UINT, false);

        case DXGI_FORMAT_B5G6R5_UNORM:
            colour->uint32[0] = (colour->uint32[2] & 0x1f)
                    | ((colour->uint32[1] & 0x3f) << 5)
                    | ((colour->uint32[0] & 0x1f) << 11);
            return vkd3d_get_format(device, DXGI_FORMAT_R16_UINT, false);

        case DXGI_FORMAT_B5G5R5A1_UNORM:
            colour->uint32[0] = vkd3d_pack_b5_colour(colour->uint32);
            return vkd3d_get_format(device, DXGI_FORMAT_R16_UINT, false);

        case DXGI_FORMAT_B4G4R4A4_UNORM:
            colour->uint32[0] = (colour->uint32[2] & 0xf)
                    | ((colour->uint32[1] & 0xf) << 4)
                    | ((colour->uint32[0] & 0xf) << 8)
                    | ((colour->uint32[3] & 0xf) << 12);
            return vkd3d_get_format(device, DXGI_FORMAT_R16_UINT, false);

        default:
            return NULL;
    }
}

static struct vkd3d_view *create_uint_view(struct d3d12_device *device, const struct vkd3d_resource_view *view,
        struct d3d12_resource *resource, VkClearColorValue *colour)
{
    struct vkd3d_texture_view_desc view_desc;
    const struct vkd3d_format *uint_format;
    struct vkd3d_view *uint_view;

    if (!(uint_format = vkd3d_find_uint_format(device, view->format->dxgi_format))
            && !(uint_format = vkd3d_fixup_clear_uav_uint_colour(device, view->format->dxgi_format, colour)))
    {
        ERR("Unhandled format %#x.\n", view->format->dxgi_format);
        return NULL;
    }

    if (d3d12_resource_is_buffer(resource))
    {
        if (!vkd3d_create_buffer_view(device, VKD3D_DESCRIPTOR_MAGIC_UAV, resource->u.vk_buffer,
                    uint_format, view->info.buffer.offset, view->info.buffer.size, resource, &uint_view))
        {
            ERR("Failed to create buffer view.\n");
            return NULL;
        }

        return uint_view;
    }

    memset(&view_desc, 0, sizeof(view_desc));
    view_desc.view_type = view->info.texture.vk_view_type;
    view_desc.format = uint_format;
    view_desc.miplevel_idx = view->info.texture.miplevel_idx;
    view_desc.miplevel_count = 1;
    view_desc.layer_idx = view->info.texture.layer_idx;
    view_desc.layer_count = view->info.texture.layer_count;
    view_desc.vk_image_aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    view_desc.usage = VK_IMAGE_USAGE_STORAGE_BIT;

    if (!vkd3d_create_texture_view(device, VKD3D_DESCRIPTOR_MAGIC_UAV,
            resource->u.vk_image, &view_desc, &uint_view))
    {
        ERR("Failed to create image view.\n");
        return NULL;
    }

    return uint_view;
}

static void STDMETHODCALLTYPE d3d12_command_list_ClearUnorderedAccessViewUint(ID3D12GraphicsCommandList6 *iface,
        D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle, D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle, ID3D12Resource *resource,
        const UINT values[4], UINT rect_count, const D3D12_RECT *rects)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    struct vkd3d_view *descriptor, *uint_view = NULL;
    struct d3d12_device *device = list->device;
    const struct vkd3d_resource_view *view;
    struct d3d12_resource *resource_impl;
    VkClearColorValue colour;

    TRACE("iface %p, gpu_handle %s, cpu_handle %s, resource %p, values %p, rect_count %u, rects %p.\n",
            iface, debug_gpu_handle(gpu_handle), debug_cpu_handle(cpu_handle), resource, values, rect_count, rects);

    resource_impl = unsafe_impl_from_ID3D12Resource(resource);
    {
        struct d3d12_desc *d = d3d12_desc_from_cpu_handle(cpu_handle);
        if (d->s.u.header && d->s.u.header->vk_descriptor_type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
        {
            const struct vkd3d_cbuffer_desc *cb = d->s.u.cb_desc;
            const VkDescriptorBufferInfo *bi = &cb->vk_cbv_info;
            const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
            VkDeviceSize off = bi->offset + cb->ssbo_pad;
            VkDeviceSize len = (bi->range != VK_WHOLE_SIZE && bi->range > cb->ssbo_pad)
                    ? ((bi->range - cb->ssbo_pad) & ~(VkDeviceSize)3) : 0;
            if (bi->buffer != VK_NULL_HANDLE && bi->buffer != device->null_resources.vk_storage_buffer && len >= 4)
            {
                d3d12_command_list_end_current_render_pass(list);
                VK_WORK(vkCmdFillBuffer, NULL, off, len, values[0], bi->buffer, off, len, values[0]);
            }
            return;
        }
    }
    if (!(descriptor = d3d12_desc_from_cpu_handle(cpu_handle)->s.u.view))
        return;
    view = &descriptor->v;
    memcpy(colour.uint32, values, sizeof(colour.uint32));

    if (view->type == VKD3D_VIEW_TYPE_IMAGE && view->info.texture.packed_b5)
        colour.uint32[0] = vkd3d_pack_b5_colour(values);

    if (view->format->type != VKD3D_FORMAT_TYPE_UINT
            && !(descriptor = uint_view = create_uint_view(device, view, resource_impl, &colour)))
    {
        ERR("Failed to create UINT view.\n");
        return;
    }

    d3d12_command_list_clear_uav(list, resource_impl, descriptor, &colour, rect_count, rects);

    if (uint_view)
        vkd3d_view_decref(uint_view, device);
}

static void STDMETHODCALLTYPE d3d12_command_list_ClearUnorderedAccessViewFloat(ID3D12GraphicsCommandList6 *iface,
        D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle, D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle, ID3D12Resource *resource,
        const float values[4], UINT rect_count, const D3D12_RECT *rects)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    struct vkd3d_view *descriptor, *uint_view = NULL;
    struct d3d12_device *device = list->device;
    const struct vkd3d_resource_view *view;
    struct d3d12_resource *resource_impl;
    VkClearColorValue colour;

    TRACE("iface %p, gpu_handle %s, cpu_handle %s, resource %p, values %p, rect_count %u, rects %p.\n",
            iface, debug_gpu_handle(gpu_handle), debug_cpu_handle(cpu_handle), resource, values, rect_count, rects);

    resource_impl = unsafe_impl_from_ID3D12Resource(resource);
    {
        struct d3d12_desc *d = d3d12_desc_from_cpu_handle(cpu_handle);
        if (d->s.u.header && d->s.u.header->vk_descriptor_type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
        {
            const struct vkd3d_cbuffer_desc *cb = d->s.u.cb_desc;
            const VkDescriptorBufferInfo *bi = &cb->vk_cbv_info;
            const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
            VkDeviceSize off = bi->offset + cb->ssbo_pad;
            VkDeviceSize len = (bi->range != VK_WHOLE_SIZE && bi->range > cb->ssbo_pad)
                    ? ((bi->range - cb->ssbo_pad) & ~(VkDeviceSize)3) : 0;
            if (bi->buffer != VK_NULL_HANDLE && bi->buffer != device->null_resources.vk_storage_buffer && len >= 4)
            {
                uint32_t fill_u32;
                memcpy(&fill_u32, &values[0], sizeof(fill_u32));
                d3d12_command_list_end_current_render_pass(list);
                VK_WORK(vkCmdFillBuffer, NULL, off, len, fill_u32, bi->buffer, off, len, fill_u32);
            }
            return;
        }
    }
    if (!(descriptor = d3d12_desc_from_cpu_handle(cpu_handle)->s.u.view))
        return;
    view = &descriptor->v;
    memcpy(colour.float32, values, sizeof(colour.float32));

    if (view->type == VKD3D_VIEW_TYPE_IMAGE && view->info.texture.packed_b5)
    {
        uint32_t channels[4];
        unsigned int i;

        for (i = 0; i < ARRAY_SIZE(channels); ++i)
        {
            float scaled = fminf(fmaxf(values[i], 0.0f), 1.0f) * (i == 3 ? 1.0f : 31.0f);
            uint32_t whole = (uint32_t)scaled;
            float fraction = scaled - whole;
            channels[i] = whole + (fraction > 0.5f || (fraction == 0.5f && (whole & 1)));
        }
        colour.uint32[0] = vkd3d_pack_b5_colour(channels);
    }

    if (view->format->type == VKD3D_FORMAT_TYPE_SINT
            && !(descriptor = uint_view = create_uint_view(device, view, resource_impl, &colour)))
    {
        ERR("Failed to create UINT view.\n");
        return;
    }

    d3d12_command_list_clear_uav(list, resource_impl, descriptor, &colour, rect_count, rects);

    if (uint_view)
        vkd3d_view_decref(uint_view, device);
}

static void STDMETHODCALLTYPE d3d12_command_list_DiscardResource(ID3D12GraphicsCommandList6 *iface,
        ID3D12Resource *resource, const D3D12_DISCARD_REGION *region)
{
    FIXME_ONCE("iface %p, resource %p, region %p stub!\n", iface, resource, region);
}

static void STDMETHODCALLTYPE d3d12_command_list_BeginQuery(ID3D12GraphicsCommandList6 *iface,
        ID3D12QueryHeap *heap, D3D12_QUERY_TYPE type, UINT index)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    struct d3d12_query_heap *query_heap = unsafe_impl_from_ID3D12QueryHeap(heap);
    const struct vkd3d_vk_device_procs *vk_procs;
    VkQueryControlFlags flags = 0;

    TRACE("iface %p, heap %p, type %#x, index %u.\n", iface, heap, type, index);

    vk_procs = &list->device->vk_procs;

    d3d12_command_list_end_current_render_pass(list);

    VK_CALL(vkCmdResetQueryPool(list->vk_command_buffer, query_heap->vk_query_pool, index, 1));

    if (type == D3D12_QUERY_TYPE_OCCLUSION)
        flags = VK_QUERY_CONTROL_PRECISE_BIT;

    if (D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 <= type && type <= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3)
    {
        unsigned int stream_index = type - D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0;
        VK_CALL(vkCmdBeginQueryIndexedEXT(list->vk_command_buffer,
                query_heap->vk_query_pool, index, flags, stream_index));
        return;
    }

    VK_CALL(vkCmdBeginQuery(list->vk_command_buffer, query_heap->vk_query_pool, index, flags));
}

static void STDMETHODCALLTYPE d3d12_command_list_EndQuery(ID3D12GraphicsCommandList6 *iface,
        ID3D12QueryHeap *heap, D3D12_QUERY_TYPE type, UINT index)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    struct d3d12_query_heap *query_heap = unsafe_impl_from_ID3D12QueryHeap(heap);
    const struct vkd3d_vk_device_procs *vk_procs;

    TRACE("iface %p, heap %p, type %#x, index %u.\n", iface, heap, type, index);

    vk_procs = &list->device->vk_procs;

    if (type == D3D12_QUERY_TYPE_TIMESTAMP)
    {
        static int no_rp_split = -1;
        if (no_rp_split < 0)
        {
            const char *e = getenv("XS_TS_NO_RP_SPLIT");
            no_rp_split = (e && atoi(e) > 0) ? 1 : 0;
        }
        d3d12_query_heap_mark_result_as_available(query_heap, index);
        if (no_rp_split)
        {
            if (index == 0)
            {
                d3d12_command_list_end_current_render_pass(list);
                VK_CALL(vkCmdResetQueryPool(list->vk_command_buffer, query_heap->vk_query_pool, 0, query_heap->count));
            }
            VK_CALL(vkCmdWriteTimestamp(list->vk_command_buffer,
                    VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, query_heap->vk_query_pool, index));
            return;
        }
        d3d12_command_list_end_current_render_pass(list);
        VK_CALL(vkCmdResetQueryPool(list->vk_command_buffer, query_heap->vk_query_pool, index, 1));
        VK_CALL(vkCmdWriteTimestamp(list->vk_command_buffer,
                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, query_heap->vk_query_pool, index));
        return;
    }

    d3d12_command_list_end_current_render_pass(list);

    d3d12_query_heap_mark_result_as_available(query_heap, index);

    if (D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 <= type && type <= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3)
    {
        unsigned int stream_index = type - D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0;
        VK_CALL(vkCmdEndQueryIndexedEXT(list->vk_command_buffer,
                query_heap->vk_query_pool, index, stream_index));
        return;
    }

    VK_CALL(vkCmdEndQuery(list->vk_command_buffer, query_heap->vk_query_pool, index));
}

static size_t get_query_stride(D3D12_QUERY_TYPE type)
{
    if (type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS)
        return sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);

    if (D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 <= type && type <= D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3)
        return sizeof(D3D12_QUERY_DATA_SO_STATISTICS);

    return sizeof(uint64_t);
}

static void STDMETHODCALLTYPE d3d12_command_list_ResolveQueryData(ID3D12GraphicsCommandList6 *iface,
        ID3D12QueryHeap *heap, D3D12_QUERY_TYPE type, UINT start_index, UINT query_count,
        ID3D12Resource *dst_buffer, UINT64 aligned_dst_buffer_offset)
{
    const struct d3d12_query_heap *query_heap = unsafe_impl_from_ID3D12QueryHeap(heap);
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    struct d3d12_resource *buffer = unsafe_impl_from_ID3D12Resource(dst_buffer);
    const struct vkd3d_vk_device_procs *vk_procs;
    unsigned int i, first, count;
    VkDeviceSize offset, stride;

    TRACE("iface %p, heap %p, type %#x, start_index %u, query_count %u, "
            "dst_buffer %p, aligned_dst_buffer_offset %#"PRIx64".\n",
            iface, heap, type, start_index, query_count,
            dst_buffer, aligned_dst_buffer_offset);

    vk_procs = &list->device->vk_procs;

    /* Vulkan is less strict than D3D12 here. Vulkan implementations are free
     * to return any non-zero result for binary occlusion with at least one
     * sample passing, while D3D12 guarantees that the result is 1 then.
     *
     * For example, the Nvidia binary blob drivers on Linux seem to always
     * count precisely, even when it was signalled that non-precise is enough.
     */
    if (type == D3D12_QUERY_TYPE_BINARY_OCCLUSION)
        FIXME_ONCE("D3D12 guarantees binary occlusion queries result in only 0 and 1.\n");

    if (!d3d12_resource_is_buffer(buffer))
    {
        WARN("Destination resource is not a buffer.\n");
        return;
    }

    d3d12_command_list_end_current_render_pass(list);

    stride = get_query_stride(type);
    aligned_dst_buffer_offset += buffer->buffer_offset;

    count = 0;
    first = start_index;
    offset = aligned_dst_buffer_offset;
    for (i = 0; i < query_count; ++i)
    {
        if (d3d12_query_heap_is_result_available(query_heap, start_index + i))
        {
            ++count;
        }
        else
        {
            if (count)
            {
                VK_WORK(vkCmdCopyQueryPoolResults, NULL, first, count, offset,
                        query_heap->vk_query_pool, first, count, buffer->u.vk_buffer,
                        offset, stride, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
                if (vkd3d_xfer_diag_on()) { __atomic_add_fetch(&vkd3d_xfer_diag.cpy_qry_n, 1, __ATOMIC_RELAXED); vkd3d_xfer_diag_op(list->vk_command_buffer, "QRY", first, count, stride); }
            }
            count = 0;
            first = start_index + i;
            offset = aligned_dst_buffer_offset + i * stride;

            /* We cannot copy query results if a query was not issued:
             *
             *   "If the query does not become available in a finite amount of
             *   time (e.g. due to not issuing a query since the last reset),
             *   a VK_ERROR_DEVICE_LOST error may occur."
             */
            VK_WORK(vkCmdFillBuffer, NULL, offset, stride, 0x00000000,
                    buffer->u.vk_buffer, offset, stride, 0x00000000);

            ++first;
            offset += stride;
        }
    }

    if (count)
    {
        VK_WORK(vkCmdCopyQueryPoolResults, NULL, first, count, offset,
                query_heap->vk_query_pool, first, count, buffer->u.vk_buffer,
                offset, stride, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        if (vkd3d_xfer_diag_on()) { __atomic_add_fetch(&vkd3d_xfer_diag.cpy_qry_n, 1, __ATOMIC_RELAXED); vkd3d_xfer_diag_op(list->vk_command_buffer, "QRY", first, count, stride); }
    }
}

static void STDMETHODCALLTYPE d3d12_command_list_SetPredication(ID3D12GraphicsCommandList6 *iface,
        ID3D12Resource *buffer, UINT64 aligned_buffer_offset, D3D12_PREDICATION_OP operation)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    struct d3d12_resource *resource = unsafe_impl_from_ID3D12Resource(buffer);
    const struct vkd3d_vulkan_info *vk_info = &list->device->vk_info;
    const struct vkd3d_vk_device_procs *vk_procs;

    TRACE("iface %p, buffer %p, aligned_buffer_offset %#"PRIx64", operation %#x.\n",
            iface, buffer, aligned_buffer_offset, operation);

    if (!vk_info->EXT_conditional_rendering)
    {
        FIXME("Vulkan conditional rendering extension not present. Conditional rendering not supported.\n");
        return;
    }

    vk_procs = &list->device->vk_procs;

    /* FIXME: Add support for conditional rendering in render passes. */
    d3d12_command_list_end_current_render_pass(list);

    if (resource)
    {
        VkConditionalRenderingBeginInfoEXT cond_info;

        if (aligned_buffer_offset & (sizeof(uint64_t) - 1))
        {
            WARN("Unaligned predicate argument buffer offset %#"PRIx64".\n", aligned_buffer_offset);
            return;
        }

        if (!d3d12_resource_is_buffer(resource))
        {
            WARN("Predicate arguments must be stored in a buffer resource.\n");
            return;
        }

        FIXME_ONCE("Predication doesn't support clear and copy commands, "
                "and predication values are treated as 32-bit values.\n");

        cond_info.sType = VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT;
        cond_info.pNext = NULL;
        cond_info.buffer = resource->u.vk_buffer;
        cond_info.offset = resource->buffer_offset + aligned_buffer_offset;
        switch (operation)
        {
            case D3D12_PREDICATION_OP_EQUAL_ZERO:
                cond_info.flags = 0;
                break;

            case D3D12_PREDICATION_OP_NOT_EQUAL_ZERO:
                cond_info.flags = VK_CONDITIONAL_RENDERING_INVERTED_BIT_EXT;
                break;

            default:
                FIXME("Unhandled predication operation %#x.\n", operation);
                return;
        }

        if (list->is_predicated)
            VK_CALL(vkCmdEndConditionalRenderingEXT(list->vk_command_buffer));
        VK_CALL(vkCmdBeginConditionalRenderingEXT(list->vk_command_buffer, &cond_info));
        list->is_predicated = true;
    }
    else if (list->is_predicated)
    {
        VK_CALL(vkCmdEndConditionalRenderingEXT(list->vk_command_buffer));
        list->is_predicated = false;
    }
}

static void STDMETHODCALLTYPE d3d12_command_list_SetMarker(ID3D12GraphicsCommandList6 *iface,
        UINT metadata, const void *data, UINT size)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    uint64_t marker = 0;

    TRACE("iface %p, metadata %#x, data %p, size %u.\n", iface, metadata, data, size);

    /* With VK_NV_device_diagnostic_checkpoints a marker becomes a GPU checkpoint whose last
     * reached value per pipeline stage is reported after a device loss. */
    if (!list->device->vk_info.NV_device_diagnostic_checkpoints || list->device->queue_checkpoints || !data || !size)
        return;
    memcpy(&marker, data, min(size, sizeof(marker)));
    VK_CALL(vkCmdSetCheckpointNV(list->vk_command_buffer, (const void *)(uintptr_t)marker));
}

struct vkd3d_checkpoint_stages
{
    uintptr_t bottom, top;
};

/* The two stages can be many lists apart. A recording ID is allocated
 * at Reset, so use the captured submission order, never numeric ID order.
 * A replay of either endpoint leaves the interval ambiguous. */
static unsigned int vkd3d_checkpoint_position(const struct vkd3d_checkpoint_entry *entries,
        unsigned int count, uintptr_t marker)
{
    uintptr_t id = marker & ~(uintptr_t)VKD3D_CHECKPOINT_MASK;
    unsigned int ordinal = (marker & VKD3D_CHECKPOINT_MASK) >> 1;
    unsigned int i, pos = count;

    if (!id || ordinal == VKD3D_CHECKPOINT_MASK >> 1) return count;
    for (i = 0; i < count; ++i)
    {
        if (entries[i].recording.id != id) continue;
        if (pos != count || ordinal > entries[i].recording.operations) return count;
        pos = i;
    }
    return pos;
}

/* Collect only on a fault report. Bound both the log volume and the number
 * of ring scans. Report even empty or clipped ranges so the reader can tell
 * a hole in the history from a list with no tracked work. */
static void vkd3d_report_checkpoint_span(struct vkd3d_checkpoint_ops *ops, const char *name,
        uint32_t report, const struct vkd3d_checkpoint_entry *entries, uint64_t base,
        unsigned int count, const struct vkd3d_checkpoint_stages *stages, uint64_t completed)
{
    unsigned int begin, end, i, j, budget = stages ? 4096 : 8192, scans = stages ? 64 : 256;
    struct vkd3d_checkpoint_op *window;

    if (!ops || !count) return;
    if (stages)
    {
        if (!stages->bottom || !stages->top) return;
        begin = vkd3d_checkpoint_position(entries, count, stages->bottom);
        end = vkd3d_checkpoint_position(entries, count, stages->top);
        if (begin > end || end == count) return;
    }
    else
    {
        /* On timeout only the last CPU observation of the retirement
         * timeline is available. It can lag real GPU progress. Match the
         * signal value attached to this attempt, never the batch number. */
        for (begin = 0; begin < count && entries[begin].retire_seq <= completed; ++begin) {}
        if (begin == count) return;
        end = count - 1;
        ERR("QUEUE_PENDING queue=%s report=%u completed=%"PRIu64" first=%"PRIu64" last=%"PRIu64
                " sequence=%"PRIu64" index=%u\n", name, report, completed, base + begin, base + end,
                entries[begin].retire_seq, entries[begin].index);
    }
    if (!(window = vkd3d_malloc(budget * sizeof(*window)))) return;

    for (i = begin; i <= end; ++i)
    {
        const struct vkd3d_checkpoint_recording *r = &entries[i].recording;
        unsigned int first = 1, last = r->operations, n, ordinal;

        if (stages && i == begin)
        {
            ordinal = (stages->bottom & VKD3D_CHECKPOINT_MASK) >> 1;
            if (ordinal) first = ordinal + (stages->bottom & 1);
            else if (stages->bottom & 1) first = r->operations + 1;
        }
        if (stages && i == end)
        {
            ordinal = (stages->top & VKD3D_CHECKPOINT_MASK) >> 1;
            /* In grouped mode the next marker follows the whole group.
             * Per-command mode has a separate marker before each command. */
            if (ordinal || !(stages->top & 1))
                last = min(last, ordinal + (ops->stride > 1 ? ops->stride : 0));
        }
        if (first > last + 1) break;
        n = scans ? min(last + 1 - first, budget) : 0;
        ERR("QUEUE_SPAN queue=%s report=%u pos=%"PRIu64" recording=%#"PRIx64" first=%u last=%u limit=%u\n",
                name, report, base + i, (uint64_t)r->id, first, last, n);
        if (!n) continue;
        --scans;
        budget -= n;
        memset(window, 0, n * sizeof(*window));
        vkd3d_mutex_lock(&ops->mutex);
        for (j = 0; j < ARRAY_SIZE(ops->entries); ++j)
        {
            const struct vkd3d_checkpoint_op *op = &ops->entries[(ops->cursor - 1 - j) % ARRAY_SIZE(ops->entries)];

            if (!op->id) break;
            if ((op->id & ~(uintptr_t)VKD3D_CHECKPOINT_MASK) != r->id) continue;
            ordinal = (op->id & VKD3D_CHECKPOINT_MASK) >> 1;
            if (ordinal < first) break;
            if (ordinal - first < n) window[ordinal - first] = *op;
            if (ordinal == first) break;
        }
        vkd3d_mutex_unlock(&ops->mutex);
        for (j = 0; j < n; ++j)
        {
            const struct vkd3d_checkpoint_op *op = &window[j];

            if (!op->id) continue;
            ERR("QUEUE_WORK queue=%s report=%u pos=%"PRIu64" recording=%#"PRIx64" ordinal=%u op=%s"
                    " shader=%016"PRIx64" ps=%016"PRIx64" bytes=%zu ps_bytes=%zu a=%"PRIu64" b=%"PRIu64" c=%"PRIu64
                    " recorder=%s\n", name, report, base + i, (uint64_t)r->id, first + j, op->site->name,
                    op->shader, op->ps, op->shader_size, op->ps_size, op->a, op->b, op->c, op->site->recorder);
        }
    }
    vkd3d_free(window);
}

static void vkd3d_queue_report_history(struct vkd3d_queue *queue, const char *name, uint32_t report,
        const struct vkd3d_checkpoint_stages *stages)
{
    struct vkd3d_checkpoint_history *history = queue->checkpoint_history;
    struct vkd3d_checkpoint_entry *entries;
    unsigned int count, i;
    uint64_t first, completed;

    if (!history || !(entries = vkd3d_malloc(sizeof(history->entries))))
    {
        ERR("Missing queue history for %s on device %p.\n", name, queue->device);
        return;
    }
    vkd3d_mutex_lock(&history->mutex);
    count = min(history->total, ARRAY_SIZE(history->entries));
    first = history->total - count;
    for (i = 0; i < count; ++i)
        entries[i] = history->entries[(first + i) % ARRAY_SIZE(history->entries)];
    vkd3d_mutex_unlock(&history->mutex);

    ERR("QUEUE_WINDOW queue=%s report=%u first=%"PRIu64" count=%u\n", name, report, first, count);
    for (i = 0; i < count; ++i)
        ERR("QUEUE_HISTORY queue=%s report=%u pos=%"PRIu64" batch=%"PRIu64" index=%u/%u list=%p begin=%#"PRIx64
                " ops=%u retire=%"PRIu64"\n", name, report, first + i, entries[i].batch, entries[i].index, entries[i].count,
                (void *)entries[i].recording.list, (uint64_t)entries[i].recording.id, entries[i].recording.operations,
                entries[i].retire_seq);
    completed = __atomic_load_n(&queue->retire_completed_seq, __ATOMIC_ACQUIRE);
    vkd3d_report_checkpoint_span(queue->device->checkpoint_ops, name, report, entries, first, count, stages, completed);
    if (!stages && queue->device->checkpoint_ops && queue->retire_timeline && count
            && entries[count - 1].retire_seq > completed)
    {
        history->timeout_name = name;
        vkd3d_atomic_exchange_u32(&history->timeout_report, report);
    }
    vkd3d_free(entries);
}

/* Only the native buffer registry uses the same address space as the driver.
 * Copy numbers under its lock. Neither a retired object nor a live pointer
 * observed here may be dereferenced once the allocation lock is dropped. */
static void vkd3d_report_fault_buffers(struct vkd3d_gpu_va_allocator *allocator, uint32_t report,
        unsigned int index, const VkDeviceFaultAddressInfoEXT *address)
{
    struct vkd3d_retired_buffer matches[2][8];
    uint64_t mask = address->addressPrecision - 1;
    uint64_t low = address->reportedAddress & ~mask, high = address->reportedAddress | mask;
    size_t i, n, live, retired, counts[2] = {0};
    unsigned int j;

    if ((address->addressType != VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT
            && address->addressType != VK_DEVICE_FAULT_ADDRESS_TYPE_WRITE_INVALID_EXT)
            || !address->addressPrecision || (mask & address->addressPrecision))
        return;

    vkd3d_mutex_lock(&allocator->mutex);
    live = allocator->native_allocation_count;
    retired = min(allocator->retired_count, VKD3D_RETIRED_BUFFER_COUNT);
    for (j = 0; j < 2; ++j)
    {
        n = j ? retired : live;
        for (i = 0; i < n; ++i)
        {
            struct vkd3d_retired_buffer buffer;

            if (j)
                buffer = allocator->retired[(allocator->retired_count - 1 - i) % VKD3D_RETIRED_BUFFER_COUNT];
            else
            {
                const struct vkd3d_gpu_va_allocation *a = &allocator->native_allocations[i];
                buffer = (struct vkd3d_retired_buffer){a->base, a->size, (uintptr_t)a->ptr};
            }
            if (buffer.base > high || (buffer.base < low && low - buffer.base >= buffer.size))
                continue;
            if (counts[j] < ARRAY_SIZE(matches[j]))
                matches[j][counts[j]] = buffer;
            ++counts[j];
        }
    }
    vkd3d_mutex_unlock(&allocator->mutex);

    ERR("VKFAULT_NATIVE report=%u index=%u low=%#"PRIx64" high=%#"PRIx64
            " live=%zu retired=%zu live_hits=%zu retired_hits=%zu\n",
            report, index, low, high, live, retired, counts[0], counts[1]);
    for (j = 0; j < 2; ++j)
        for (i = 0; i < min(counts[j], ARRAY_SIZE(matches[j])); ++i)
            ERR("VKFAULT_BUFFER report=%u index=%u state=%s base=%#"PRIx64" size=%"PRIu64" resource=%#"PRIx64"\n",
                    report, index, j ? "retired" : "live", matches[j][i].base, matches[j][i].size,
                    (uint64_t)matches[j][i].resource);
}

static void vkd3d_report_fault_addresses(struct d3d12_device *device, uint32_t report)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkDeviceFaultCountsEXT counts = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
    VkDeviceFaultInfoEXT info = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
    VkDeviceFaultAddressInfoEXT addresses[64];
    VkDeviceFaultVendorInfoEXT vendors[8];
    unsigned int i;
    VkResult vr;

    if (!device->vk_info.EXT_device_fault || !vk_procs->vkGetDeviceFaultInfoEXT)
        return;

    /* Avoid allocating on a failing device. Ask for the description even
     * when the driver has no addresses and preserve partial results. */
    vr = VK_CALL(vkGetDeviceFaultInfoEXT(device->vk_device, &counts, NULL));
    ERR("VKFAULT_COUNTS report=%u result=%d addresses=%u vendor=%u binary=%"PRIu64"\n", report, vr,
            counts.addressInfoCount, counts.vendorInfoCount, (uint64_t)counts.vendorBinarySize);
    if (vr != VK_SUCCESS) return;

    counts.addressInfoCount = min(counts.addressInfoCount, ARRAY_SIZE(addresses));
    counts.vendorInfoCount = min(counts.vendorInfoCount, ARRAY_SIZE(vendors));
    counts.vendorBinarySize = 0;
    info.pAddressInfos = addresses;
    info.pVendorInfos = vendors;
    vr = VK_CALL(vkGetDeviceFaultInfoEXT(device->vk_device, &counts, &info));
    if (vr != VK_SUCCESS && vr != VK_INCOMPLETE)
    {
        ERR("VKFAULT_DETAIL report=%u result=%d\n", report, vr);
        return;
    }
    ERR("VKFAULT_DETAIL report=%u result=%d description=%.*s\n", report, vr,
            (int)sizeof(info.description), info.description);
    for (i = 0; i < min(counts.addressInfoCount, ARRAY_SIZE(addresses)); ++i)
    {
        ERR("VKFAULT_ADDRESS report=%u index=%u type=%u address=%#"PRIx64" precision=%#"PRIx64"\n",
                report, i, addresses[i].addressType, (uint64_t)addresses[i].reportedAddress,
                (uint64_t)addresses[i].addressPrecision);
        vkd3d_report_fault_buffers(&device->gpu_va_allocator, report, i, &addresses[i]);
        if (device->vk_info.EXT_device_address_binding_report)
            vkd3d_report_address_bindings(device->vkd3d_instance, report, i, &addresses[i]);
    }
    for (i = 0; i < min(counts.vendorInfoCount, ARRAY_SIZE(vendors)); ++i)
        ERR("VKFAULT_VENDOR report=%u code=%#"PRIx64" data=%#"PRIx64" description=%.*s\n",
                report, (uint64_t)vendors[i].vendorFaultCode, (uint64_t)vendors[i].vendorFaultData,
                (int)sizeof(vendors[i].description), vendors[i].description);
}

/* A driver may stop at a list boundary, or just outside the interesting
 * draw. Recover adjacent commands of that exact recording, even when other
 * threads interleaved their writes to the ring. Never inspect a live PSO. */
static void vkd3d_report_checkpoint(struct d3d12_device *device, const char *queue,
        uint32_t report, const VkCheckpointDataNV *data)
{
    uintptr_t marker = (uintptr_t)data->pCheckpointMarker;
    uintptr_t recording = marker & ~(uintptr_t)VKD3D_CHECKPOINT_MASK;
    unsigned int ordinal = (marker & VKD3D_CHECKPOINT_MASK) >> 1;
    struct vkd3d_checkpoint_ops *ops = device->checkpoint_ops;
    struct vkd3d_checkpoint_op window[4 + VKD3D_MAX_CHECKPOINT_STRIDE] = {0};
    unsigned int i, center = ordinal, after = 3;

    if (!ops || !ordinal)
        ERR("CHECKPOINT queue=%s stage=%#x marker=%#"PRIx64" report=%u mode=%s\n",
                queue, data->stage, (uint64_t)marker, report, device->queue_checkpoints ? "list" : "op");
    if (!ops || !marker) return;

    /* A stopped stage may be anywhere before the next progress marker.
     * At list begin the window is centered on operation one. Never cross
     * into another recording, including after a Reset or ring wrap. */
    if (ops->stride > 1 && (ordinal || !(marker & 1)))
        after = ops->stride - !ordinal;

    vkd3d_mutex_lock(&ops->mutex);
    for (i = 0; i < ARRAY_SIZE(ops->entries); ++i)
    {
        const struct vkd3d_checkpoint_op *op = &ops->entries[(ops->cursor - 1 - i) % ARRAY_SIZE(ops->entries)];
        unsigned int index;

        if (!op->id || (op->id & ~(uintptr_t)VKD3D_CHECKPOINT_MASK) != recording) continue;
        index = (op->id & VKD3D_CHECKPOINT_MASK) >> 1;
        if (!center) center = marker & 1 ? index : 1;
        if (index + 3 < center) break;
        if (index <= center + after) window[index + 3 - center] = *op;
    }
    vkd3d_mutex_unlock(&ops->mutex);

    if (ordinal && !window[3].id)
        ERR("CHECKPOINT queue=%s stage=%#x marker=%#"PRIx64" report=%u mode=list"
                " recording=%#"PRIx64" ordinal=%u detail=%s\n", queue, data->stage,
                (uint64_t)marker, report, (uint64_t)recording, ordinal,
                ordinal == (VKD3D_CHECKPOINT_MASK >> 1) ? "overflow" : "evicted");

    for (i = 0; i < ARRAY_SIZE(window); ++i)
    {
        const struct vkd3d_checkpoint_op *op = &window[i];
        if (!op->id) continue;
        ERR("%s queue=%s stage=%#x marker=%#"PRIx64" report=%u mode=list"
                " recording=%#"PRIx64" ordinal=%u op=%s shader=%016"PRIx64" ps=%016"PRIx64
                " bytes=%zu ps_bytes=%zu a=%"PRIu64" b=%"PRIu64" c=%"PRIu64" recorder=%s\n",
                ordinal && i == 3 ? "CHECKPOINT" : "CHECKPOINT_NEAR", queue, data->stage,
                (uint64_t)marker, report, (uint64_t)recording, center + i - 3, op->site->name,
                op->shader, op->ps, op->shader_size, op->ps_size, op->a, op->b, op->c, op->site->recorder);
    }
}

void vkd3d_device_report_fault(struct d3d12_device *device, VkResult reason)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    static const char * const names[] = {"direct", "async_direct", "compute", "copy", "fg_render", "fg_present", "fg_compute"};
    static uint32_t report_serial;
    struct vkd3d_queue *queues[ARRAY_SIZE(names)];
    struct vkd3d_checkpoint_stages stages[ARRAY_SIZE(names)] = {0};
    uint32_t report;
    unsigned int q, i;

    if (reason == VK_ERROR_DEVICE_LOST)
        d3d12_device_mark_as_removed(device, DXGI_ERROR_DEVICE_REMOVED, "Vulkan device lost.");

    if (!device->vk_info.NV_device_diagnostic_checkpoints
            && !(reason == VK_ERROR_DEVICE_LOST && device->vk_info.EXT_device_fault))
        return;
    if (reason == VK_TIMEOUT)
    {
        if (vkd3d_atomic_exchange_u32(&device->checkpoint_timeout_reported, 1)) return;
        ERR("GPU timeout on device %p. No device loss confirmed, skipping NV query.\n", device);
    }
    else if (reason != VK_ERROR_DEVICE_LOST || vkd3d_atomic_exchange_u32(&device->checkpoint_loss_reported, 1))
        return;

    report = vkd3d_atomic_increment_u32(&report_serial);
    if (reason == VK_ERROR_DEVICE_LOST)
        vkd3d_report_fault_addresses(device, report);
    if (!device->vk_info.NV_device_diagnostic_checkpoints)
        return;
    ERR("QUEUE_REPORT report=%u device=%p reason=%d mode=%s work=%u stride=%u\n", report, device, reason,
            device->queue_checkpoints ? "list" : "op", !!device->checkpoint_ops,
            device->checkpoint_ops ? device->checkpoint_ops->stride : 0);
    queues[0] = device->direct_queue;
    queues[1] = device->async_direct_queue;
    queues[2] = device->compute_queue;
    queues[3] = device->copy_queue;
    queues[4] = device->latency_queues[0];
    queues[5] = device->latency_queues[1];
    queues[6] = device->latency_compute_queue;
    for (q = 0; q < ARRAY_SIZE(queues); ++q)
    {
        VkCheckpointDataNV *data;
        uint32_t count = 0;

        for (i = 0; i < q && queues[i] != queues[q]; ++i) {}
        if (!queues[q] || i != q)
        {
            queues[q] = NULL;
            continue;
        }
        /* VUID-vkGetQueueCheckpointDataNV-queue-02025 requires device loss. */
        if (reason != VK_ERROR_DEVICE_LOST) continue;
        VK_CALL(vkGetQueueCheckpointDataNV(queues[q]->vk_queue, &count, NULL));
        if (!count)
        {
            ERR("No checkpoint markers for %s on device %p.\n", names[q], device);
            continue;
        }
        if (!(data = vkd3d_calloc(count, sizeof(*data))))
        {
            ERR("Failed to allocate %u checkpoints for %s on device %p.\n", count, names[q], device);
            continue;
        }
        for (i = 0; i < count; ++i)
            data[i].sType = VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV;
        VK_CALL(vkGetQueueCheckpointDataNV(queues[q]->vk_queue, &count, data));
        for (i = 0; i < count; ++i)
        {
            vkd3d_report_checkpoint(device, names[q], report, &data[i]);
            if (data[i].stage == VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT)
                stages[q].bottom = (uintptr_t)data[i].pCheckpointMarker;
            else if (data[i].stage == VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT)
                stages[q].top = (uintptr_t)data[i].pCheckpointMarker;
        }
        vkd3d_free(data);
    }
    if (device->queue_checkpoints)
    {
        for (q = 0; q < ARRAY_SIZE(queues); ++q)
            if (queues[q]) vkd3d_queue_report_history(queues[q], names[q], report,
                    reason == VK_ERROR_DEVICE_LOST ? &stages[q] : NULL);
    }
}

static void STDMETHODCALLTYPE d3d12_command_list_BeginEvent(ID3D12GraphicsCommandList6 *iface,
        UINT metadata, const void *data, UINT size)
{
    FIXME("iface %p, metadata %#x, data %p, size %u stub!\n", iface, metadata, data, size);
}

static void STDMETHODCALLTYPE d3d12_command_list_EndEvent(ID3D12GraphicsCommandList6 *iface)
{
    FIXME("iface %p stub!\n", iface);
}

STATIC_ASSERT(sizeof(VkDispatchIndirectCommand) == sizeof(D3D12_DISPATCH_ARGUMENTS));
STATIC_ASSERT(sizeof(VkDrawIndexedIndirectCommand) == sizeof(D3D12_DRAW_INDEXED_ARGUMENTS));
STATIC_ASSERT(sizeof(VkDrawIndirectCommand) == sizeof(D3D12_DRAW_ARGUMENTS));

static void STDMETHODCALLTYPE d3d12_command_list_ExecuteIndirect(ID3D12GraphicsCommandList6 *iface,
        ID3D12CommandSignature *command_signature, UINT max_command_count, ID3D12Resource *arg_buffer,
        UINT64 arg_buffer_offset, ID3D12Resource *count_buffer, UINT64 count_buffer_offset)
{
    struct d3d12_command_signature *sig_impl = unsafe_impl_from_ID3D12CommandSignature(command_signature);
    struct d3d12_resource *count_impl = unsafe_impl_from_ID3D12Resource(count_buffer);
    struct d3d12_resource *arg_impl = unsafe_impl_from_ID3D12Resource(arg_buffer);
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    const D3D12_COMMAND_SIGNATURE_DESC *signature_desc;
    const struct vkd3d_vk_device_procs *vk_procs;
    unsigned int i;

    TRACE("iface %p, command_signature %p, max_command_count %u, arg_buffer %p, "
            "arg_buffer_offset %#"PRIx64", count_buffer %p, count_buffer_offset %#"PRIx64".\n",
            iface, command_signature, max_command_count, arg_buffer, arg_buffer_offset,
            count_buffer, count_buffer_offset);

    vk_procs = &list->device->vk_procs;

    if (count_buffer && !list->device->vk_info.KHR_draw_indirect_count)
    {
        FIXME("Count buffers not supported by Vulkan implementation.\n");
        return;
    }

    if (arg_impl)
        arg_buffer_offset += arg_impl->buffer_offset;
    if (count_impl)
        count_buffer_offset += count_impl->buffer_offset;
    signature_desc = &sig_impl->desc;
    for (i = 0; i < signature_desc->NumArgumentDescs; ++i)
    {
        const D3D12_INDIRECT_ARGUMENT_DESC *arg_desc = &signature_desc->pArgumentDescs[i];

        switch (arg_desc->Type)
        {
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
                if (!d3d12_command_list_begin_render_pass(list))
                {
                    WARN("Failed to begin render pass, ignoring draw.\n");
                    break;
                }

                if (count_buffer)
                {
                    VK_WORK(vkCmdDrawIndirectCountKHR, list->state,
                            arg_buffer_offset, max_command_count, signature_desc->ByteStride,
                            arg_impl->u.vk_buffer,
                            arg_buffer_offset, count_impl->u.vk_buffer, count_buffer_offset,
                            max_command_count, signature_desc->ByteStride);
                }
                else
                {
                    VK_WORK(vkCmdDrawIndirect, list->state,
                            arg_buffer_offset, max_command_count, signature_desc->ByteStride,
                            arg_impl->u.vk_buffer,
                            arg_buffer_offset, max_command_count, signature_desc->ByteStride);
                }
                break;

            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
                if (!d3d12_command_list_begin_render_pass(list))
                {
                    WARN("Failed to begin render pass, ignoring draw.\n");
                    break;
                }

                d3d12_command_list_check_index_buffer_strip_cut_value(list);

                if (count_buffer)
                {
                    VK_WORK(vkCmdDrawIndexedIndirectCountKHR, list->state,
                            arg_buffer_offset, max_command_count, signature_desc->ByteStride,
                            arg_impl->u.vk_buffer,
                            arg_buffer_offset, count_impl->u.vk_buffer, count_buffer_offset,
                            max_command_count, signature_desc->ByteStride);
                }
                else
                {
                    VK_WORK(vkCmdDrawIndexedIndirect, list->state,
                            arg_buffer_offset, max_command_count, signature_desc->ByteStride,
                            arg_impl->u.vk_buffer,
                            arg_buffer_offset, max_command_count, signature_desc->ByteStride);
                }
                break;

            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
                if (count_buffer)
                {
                    FIXME("Count buffers not supported for indirect dispatch.\n");
                    break;
                }

                if (!d3d12_command_list_update_compute_state(list))
                {
                    WARN("Failed to update compute state, ignoring dispatch.\n");
                    return;
                }

                {
                    UINT cmd_idx;
                    for (cmd_idx = 0; cmd_idx < max_command_count; ++cmd_idx)
                        VK_WORK(vkCmdDispatchIndirect, list->state,
                                arg_buffer_offset + (UINT64)cmd_idx * signature_desc->ByteStride, 1, 0,
                                arg_impl->u.vk_buffer, arg_buffer_offset + (UINT64)cmd_idx * signature_desc->ByteStride);
                }
                break;

            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH:
                if (!d3d12_command_list_begin_render_pass(list))
                {
                    WARN("Failed to begin render pass, ignoring indirect mesh dispatch.\n");
                    break;
                }

                if (count_buffer && vk_procs->vkCmdDrawMeshTasksIndirectCountEXT)
                {
                    VK_WORK(vkCmdDrawMeshTasksIndirectCountEXT, list->state,
                            arg_buffer_offset, max_command_count, signature_desc->ByteStride,
                            arg_impl->u.vk_buffer,
                            arg_buffer_offset, count_impl->u.vk_buffer, count_buffer_offset,
                            max_command_count, signature_desc->ByteStride);
                }
                else if (vk_procs->vkCmdDrawMeshTasksIndirectEXT)
                {
                    VK_WORK(vkCmdDrawMeshTasksIndirectEXT, list->state,
                            arg_buffer_offset, max_command_count, signature_desc->ByteStride,
                            arg_impl->u.vk_buffer,
                            arg_buffer_offset, max_command_count, signature_desc->ByteStride);
                }
                break;

            default:
                FIXME("Ignoring unhandled argument type %#x.\n", arg_desc->Type);
                break;
        }
    }
}

static void STDMETHODCALLTYPE d3d12_command_list_AtomicCopyBufferUINT(ID3D12GraphicsCommandList6 *iface,
        ID3D12Resource *dst_buffer, UINT64 dst_offset,
        ID3D12Resource *src_buffer, UINT64 src_offset,
        UINT dependent_resource_count, ID3D12Resource * const *dependent_resources,
        const D3D12_SUBRESOURCE_RANGE_UINT64 *dependent_sub_resource_ranges)
{
    FIXME("iface %p, dst_resource %p, dst_offset %#"PRIx64", src_resource %p, "
            "src_offset %#"PRIx64", dependent_resource_count %u, "
            "dependent_resources %p, dependent_sub_resource_ranges %p stub!\n",
            iface, dst_buffer, dst_offset, src_buffer, src_offset,
            dependent_resource_count, dependent_resources, dependent_sub_resource_ranges);
}

static void STDMETHODCALLTYPE d3d12_command_list_AtomicCopyBufferUINT64(ID3D12GraphicsCommandList6 *iface,
        ID3D12Resource *dst_buffer, UINT64 dst_offset,
        ID3D12Resource *src_buffer, UINT64 src_offset,
        UINT dependent_resource_count, ID3D12Resource * const *dependent_resources,
        const D3D12_SUBRESOURCE_RANGE_UINT64 *dependent_sub_resource_ranges)
{
    FIXME("iface %p, dst_resource %p, dst_offset %#"PRIx64", src_resource %p, "
            "src_offset %#"PRIx64", dependent_resource_count %u, "
            "dependent_resources %p, dependent_sub_resource_ranges %p stub!\n",
            iface, dst_buffer, dst_offset, src_buffer, src_offset,
            dependent_resource_count, dependent_resources, dependent_sub_resource_ranges);
}

static void STDMETHODCALLTYPE d3d12_command_list_OMSetDepthBounds(ID3D12GraphicsCommandList6 *iface,
        FLOAT min, FLOAT max)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;

    TRACE("iface %p, min %.8e, max %.8e.\n", iface, min, max);

    if (isnan(max))
        max = 0.0f;
    if (isnan(min))
        min = 0.0f;

    if (!list->device->vk_info.EXT_depth_range_unrestricted && (min < 0.0f || min > 1.0f || max < 0.0f || max > 1.0f))
    {
        WARN("VK_EXT_depth_range_unrestricted was not found, clamping depth bounds to 0.0 and 1.0.\n");
        max = vkd3d_clamp(max, 0.0f, 1.0f);
        min = vkd3d_clamp(min, 0.0f, 1.0f);
    }

    list->has_depth_bounds = true;
    VK_CALL(vkCmdSetDepthBounds(list->vk_command_buffer, min, max));
}

static void STDMETHODCALLTYPE d3d12_command_list_SetSamplePositions(ID3D12GraphicsCommandList6 *iface,
        UINT sample_count, UINT pixel_count, D3D12_SAMPLE_POSITION *sample_positions)
{
    FIXME("iface %p, sample_count %u, pixel_count %u, sample_positions %p stub!\n",
            iface, sample_count, pixel_count, sample_positions);
}

static void STDMETHODCALLTYPE d3d12_command_list_ResolveSubresourceRegion(ID3D12GraphicsCommandList6 *iface,
        ID3D12Resource *dst_resource, UINT dst_sub_resource_idx, UINT dst_x, UINT dst_y,
        ID3D12Resource *src_resource, UINT src_sub_resource_idx,
        D3D12_RECT *src_rect, DXGI_FORMAT format, D3D12_RESOLVE_MODE mode)
{
    FIXME("iface %p, dst_resource %p, dst_sub_resource_idx %u, "
            "dst_x %u, dst_y %u, src_resource %p, src_sub_resource_idx %u, "
            "src_rect %p, format %#x, mode %#x stub!\n",
            iface, dst_resource, dst_sub_resource_idx, dst_x, dst_y,
            src_resource, src_sub_resource_idx, src_rect, format, mode);
}

static void STDMETHODCALLTYPE d3d12_command_list_SetViewInstanceMask(ID3D12GraphicsCommandList6 *iface, UINT mask)
{
    FIXME("iface %p, mask %#x stub!\n", iface, mask);
}

static void STDMETHODCALLTYPE d3d12_command_list_WriteBufferImmediate(ID3D12GraphicsCommandList6 *iface,
        UINT count, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *parameters,
        const D3D12_WRITEBUFFERIMMEDIATE_MODE *modes)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    struct d3d12_resource *resource;
    unsigned int i;

    FIXME("iface %p, count %u, parameters %p, modes %p stub!\n", iface, count, parameters, modes);

    for (i = 0; i < count; ++i)
    {
        resource = vkd3d_gpu_va_allocator_dereference(&list->device->gpu_va_allocator, parameters[i].Dest);
        d3d12_command_list_track_resource_usage(list, resource);
    }
}

static void STDMETHODCALLTYPE d3d12_command_list_SetProtectedResourceSession(ID3D12GraphicsCommandList6 *iface,
        ID3D12ProtectedResourceSession *protected_session)
{
    FIXME("iface %p, protected_session %p stub!\n", iface, protected_session);
}

static void STDMETHODCALLTYPE d3d12_command_list_BeginRenderPass(ID3D12GraphicsCommandList6 *iface,
        UINT count, const D3D12_RENDER_PASS_RENDER_TARGET_DESC *render_targets,
        const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *depth_stencil, D3D12_RENDER_PASS_FLAGS flags)
{
    FIXME("iface %p, count %u, render_targets %p, depth_stencil %p, flags %#x stub!\n", iface,
            count, render_targets, depth_stencil, flags);
}

static void STDMETHODCALLTYPE d3d12_command_list_EndRenderPass(ID3D12GraphicsCommandList6 *iface)
{
    FIXME("iface %p stub!\n", iface);
}

static void STDMETHODCALLTYPE d3d12_command_list_InitializeMetaCommand(ID3D12GraphicsCommandList6 *iface,
        ID3D12MetaCommand *meta_command, const void *parameters_data, SIZE_T data_size_in_bytes)
{
    FIXME("iface %p, meta_command %p, parameters_data %p, data_size_in_bytes %"PRIuPTR" stub!\n", iface,
            meta_command, parameters_data, (uintptr_t)data_size_in_bytes);
}

static void STDMETHODCALLTYPE d3d12_command_list_ExecuteMetaCommand(ID3D12GraphicsCommandList6 *iface,
        ID3D12MetaCommand *meta_command, const void *parameters_data, SIZE_T data_size_in_bytes)
{
    FIXME("iface %p, meta_command %p, parameters_data %p, data_size_in_bytes %"PRIuPTR" stub!\n", iface,
            meta_command, parameters_data, (uintptr_t)data_size_in_bytes);
}

/* Inline ray queries use native AS addresses. Keep each typed view alive with
 * its buffer even when a later recording reuses the same arena offset. */
static VkAccelerationStructureKHR vkd3d_as_view(struct d3d12_device *device,
        uint64_t va, VkDeviceSize size, VkAccelerationStructureTypeKHR type)
{
    VkAccelerationStructureDeviceAddressInfoKHR query = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
    VkAccelerationStructureCreateInfoKHR ci = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    struct vkd3d_as_view *head, *v, *created = NULL;
    struct d3d12_resource *r;
    uint64_t offset;

    if (!va || (va & 255) || !(r = vkd3d_gpu_va_allocator_dereference(&device->gpu_va_allocator, va))
            || !(r->flags & VKD3D_RESOURCE_NATIVE_GPU_VA)
            || (offset = va - r->gpu_address) >= r->desc.Width || size > r->desc.Width - offset)
        return VK_NULL_HANDLE;

    do
    {
        head = __atomic_load_n(&r->as_views, __ATOMIC_ACQUIRE);
        for (v = head; v; v = v->next)
        {
            if (v->offset != offset || v->size < size || v->type != type)
                continue;
            if (created)
            {
                VK_CALL(vkDestroyAccelerationStructureKHR(device->vk_device, created->handle, NULL));
                vkd3d_free(created);
            }
            return v->handle;
        }
        if (!created)
        {
            if (!(created = vkd3d_malloc(sizeof(*created))))
                return VK_NULL_HANDLE;
            ci.buffer = r->u.vk_buffer;
            ci.offset = r->buffer_offset + offset;
            ci.size = size;
            ci.type = type;
            if (VK_CALL(vkCreateAccelerationStructureKHR(device->vk_device, &ci, NULL, &created->handle)) < 0)
            {
                vkd3d_free(created);
                return VK_NULL_HANDLE;
            }
            query.accelerationStructure = created->handle;
            if (VK_CALL(vkGetAccelerationStructureDeviceAddressKHR(device->vk_device, &query)) != va)
            {
                VK_CALL(vkDestroyAccelerationStructureKHR(device->vk_device, created->handle, NULL));
                vkd3d_free(created);
                return VK_NULL_HANDLE;
            }
            created->offset = offset;
            created->size = size;
            created->type = type;
        }
        created->next = head;
    } while (!__atomic_compare_exchange_n(&r->as_views, &head, created, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
    return created->handle;
}

static VkDeviceAddress vkd3d_as_input(struct d3d12_device *device, uint64_t va, uint64_t bytes, unsigned int alignment)
{
    struct d3d12_resource *r;
    uint64_t base, offset;

    if (!va || !alignment || !(r = vkd3d_gpu_va_allocator_dereference(&device->gpu_va_allocator, va))
            || !(base = vkd3d_get_bound_buffer_address_ext(device, r))
            || (offset = va - r->gpu_address) >= r->desc.Width || bytes > r->desc.Width - offset
            || (base + offset) % alignment)
        return 0;
    return base + offset;
}

static bool vkd3d_as_geometry(struct d3d12_device *device, const D3D12_RAYTRACING_GEOMETRY_DESC *desc,
        VkAccelerationStructureGeometryKHR *geometry, uint32_t *count, bool build)
{
    VkAccelerationStructureGeometryTrianglesDataKHR *tri = &geometry->geometry.triangles;
    const D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC *src = &desc->u.Triangles;
    unsigned int width, alignment, index_size;
    uint64_t stride;

    if (desc->Type != D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES || !src->VertexCount)
        return false;
    geometry->geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    geometry->flags = desc->Flags & (VK_GEOMETRY_OPAQUE_BIT_KHR | VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR);
    tri->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
    switch (src->VertexFormat)
    {
        case DXGI_FORMAT_R32G32B32_FLOAT:
            tri->vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
            width = 12;
            alignment = 4;
            break;
        case DXGI_FORMAT_R32G32_FLOAT:
            tri->vertexFormat = VK_FORMAT_R32G32_SFLOAT;
            width = 8;
            alignment = 4;
            break;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
            tri->vertexFormat = src->VertexFormat == DXGI_FORMAT_R16G16B16A16_FLOAT
                    ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R16G16B16A16_SNORM;
            width = 8;
            alignment = 2;
            break;
        default:
            return false;
    }
    stride = src->VertexBuffer.StrideInBytes;
    if (stride > UINT32_MAX || stride % alignment)
        return false;
    tri->vertexStride = stride;
    tri->maxVertex = src->VertexCount - 1;
    tri->indexType = VK_INDEX_TYPE_NONE_KHR;
    *count = src->VertexCount / 3;
    if (src->IndexFormat != DXGI_FORMAT_UNKNOWN)
    {
        if (src->IndexFormat != DXGI_FORMAT_R16_UINT && src->IndexFormat != DXGI_FORMAT_R32_UINT)
            return false;
        index_size = src->IndexFormat == DXGI_FORMAT_R16_UINT ? 2 : 4;
        tri->indexType = index_size == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
        *count = src->IndexCount / 3;
        if (build && !(tri->indexData.deviceAddress = vkd3d_as_input(device, src->IndexBuffer,
                (uint64_t)src->IndexCount * index_size, index_size)))
            return false;
    }
    /* A size query only inspects the presence of the optional transform. */
    if (src->Transform3x4 && !(tri->transformData.deviceAddress = build
            ? vkd3d_as_input(device, src->Transform3x4, 48, 16) : 16))
        return false;
    return !build || (tri->vertexData.deviceAddress = vkd3d_as_input(device, src->VertexBuffer.StartAddress,
            stride * tri->maxVertex + width, alignment));
}

static const struct vkd3d_as_view *vkd3d_as_source(struct d3d12_device *device, uint64_t va)
{
    const struct vkd3d_as_view *view, *found = NULL;
    struct d3d12_resource *r;

    if (!va || !(r = vkd3d_gpu_va_allocator_dereference(&device->gpu_va_allocator, va)))
        return NULL;
    for (view = __atomic_load_n(&r->as_views, __ATOMIC_ACQUIRE); view; view = view->next)
    {
        if (view->offset != va - r->gpu_address)
            continue;
        /* Multiple sizes or types at an arena address require submission-time
         * ownership information. Never guess based on recording order. */
        if (found)
            return NULL;
        found = view;
    }
    return found;
}

static void vkd3d_as_barrier(struct d3d12_command_list *list, bool before)
{
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};

    if (before)
    {
        d3d12_command_list_end_current_render_pass(list);
        barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
        barrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR
                | VK_ACCESS_SHADER_READ_BIT;
        VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, 0, 1, &barrier, 0, NULL, 0, NULL));
    }
    else
    {
        barrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, NULL, 0, NULL));
    }
}

static bool vkd3d_as_build(struct d3d12_device *device, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS *in,
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO *out, struct d3d12_command_list *list,
        const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC *build, uint64_t view_size,
        VkAccelerationStructureBuildGeometryInfoKHR *batch_info,
        const VkAccelerationStructureBuildRangeInfoKHR **batch_range)
{
    VkAccelerationStructureBuildGeometryInfoKHR info = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    VkAccelerationStructureBuildSizesInfoKHR sizes = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    const struct vkd3d_as_view *source;
    VkDeviceSize scratch;
    VkAccelerationStructureBuildRangeInfoKHR *ranges = NULL;
    const VkAccelerationStructureBuildRangeInfoKHR *range_ptr;
    VkAccelerationStructureGeometryKHR *geometries = NULL;
    bool tlas, pointers, ok = false;
    uint32_t *counts = NULL, i, n;

    if (!device->vk_info.KHR_ray_query || !in || !in->NumDescs || (in->Flags & ~0x3fu)
            || ((in->Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE)
            && (in->Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD))
            || in->Type > D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL
            || in->DescsLayout > D3D12_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS)
        return false;
    tlas = in->Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    pointers = in->DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS;
    n = tlas ? 1 : in->NumDescs;
    if ((tlas && pointers) || (!tlas && !in->u.pGeometryDescs)
            || !(geometries = vkd3d_calloc(n, sizeof(*geometries)))
            || !(counts = vkd3d_calloc(n, sizeof(*counts)))
            || !(ranges = vkd3d_calloc(n, sizeof(*ranges))))
        goto done;
    info.type = tlas ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    /* PERFORM_UPDATE selects the operation, never a Vulkan build hint. */
    info.flags = in->Flags & ~D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
    /* XS hit programs can read all three object-space vertices. Use the
     * identical flag for the size query, initial build and updates. */
    if (!tlas) info.flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_DATA_ACCESS_BIT_KHR;
    if (in->Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE)
        info.flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
    info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    info.geometryCount = n;
    info.pGeometries = geometries;
    for (i = 0; i < n; ++i)
    {
        VkAccelerationStructureGeometryKHR *g = &geometries[i];
        g->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        if (tlas)
        {
            g->geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
            g->geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
            counts[i] = in->NumDescs;
            if (build && !(g->geometry.instances.data.deviceAddress = vkd3d_as_input(device,
                    in->u.InstanceDescs, (uint64_t)counts[i] * sizeof(D3D12_RAYTRACING_INSTANCE_DESC), 16)))
                goto done;
        }
        else
        {
            const D3D12_RAYTRACING_GEOMETRY_DESC *desc = pointers ? in->u.ppGeometryDescs[i] : &in->u.pGeometryDescs[i];
            if (!desc || !vkd3d_as_geometry(device, desc, g, &counts[i], !!build))
                goto done;
        }
        ranges[i].primitiveCount = counts[i];
    }
    VK_CALL(vkGetAccelerationStructureBuildSizesKHR(device->vk_device,
            VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, counts, &sizes));
    if (!sizes.accelerationStructureSize)
        goto done;
    if (!build)
    {
        out->ResultDataMaxSizeInBytes = sizes.accelerationStructureSize;
        out->ScratchDataSizeInBytes = sizes.buildScratchSize;
        out->UpdateScratchDataSizeInBytes = (info.flags & VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR)
                ? sizes.updateScratchSize : 0;
        ok = true;
        goto done;
    }
    scratch = sizes.buildScratchSize;
    if (in->Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE)
    {
        if (!(source = vkd3d_as_source(device, build->SourceAccelerationStructureData))
                || source->type != info.type || source->size < sizes.accelerationStructureSize)
            goto done;
        info.srcAccelerationStructure = source->handle;
        info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
        scratch = sizes.updateScratchSize;
    }
    if (scratch && !(info.scratchData.deviceAddress = vkd3d_as_input(device,
            build->ScratchAccelerationStructureData, scratch, device->vk_info.rt_scratch_alignment)))
        goto done;
    if (!view_size) view_size = sizes.accelerationStructureSize;
    if (view_size < sizes.accelerationStructureSize
            || !(info.dstAccelerationStructure = vkd3d_as_view(device,
            build->DestAccelerationStructureData, view_size, info.type)))
        goto done;
    if (batch_info)
    {
        *batch_info = info;
        *batch_range = ranges;
        vkd3d_free(counts);
        return true;
    }
    vkd3d_as_barrier(list, true);
    range_ptr = ranges;
    VK_WORK(vkCmdBuildAccelerationStructuresKHR, NULL, 1, info.type, info.mode, 1, &info, &range_ptr);
    vkd3d_as_barrier(list, false);
    ok = true;
done:
    vkd3d_free(ranges);
    vkd3d_free(counts);
    vkd3d_free(geometries);
    return ok;
}

void vkd3d_as_prebuild(struct d3d12_device *device, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS *in,
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO *out)
{
    memset(out, 0, sizeof(*out));
    vkd3d_as_build(device, in, out, NULL, NULL, 0, NULL, NULL);
}

/* Private XS entry point. The caller supplies independent in-place BLAS
 * refits with disjoint scratch slices. Prepare all of them before recording
 * so a rejected batch can be retried through the ordinary D3D12 path. */
HRESULT vkd3d_refit_batch(ID3D12GraphicsCommandList6 *iface, unsigned int count,
        const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC *builds)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    VkAccelerationStructureBuildGeometryInfoKHR infos[64];
    const VkAccelerationStructureBuildRangeInfoKHR *ranges[64];
    HRESULT hr = E_INVALIDARG;
    unsigned int i;

    if (!count || count > ARRAY_SIZE(infos) || !builds || !list->is_recording
            || list->type == D3D12_COMMAND_LIST_TYPE_COPY) return E_INVALIDARG;
    for (i = 0; i < count; ++i)
    {
        const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC *b = &builds[i];
        if (b->Inputs.Type != D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL
                || !(b->Inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE)
                || b->SourceAccelerationStructureData != b->DestAccelerationStructureData
                || !vkd3d_as_build(list->device, &b->Inputs, NULL, list, b, 0, &infos[i], &ranges[i]))
            goto done;
    }
    vkd3d_as_barrier(list, true);
    VK_WORK(vkCmdBuildAccelerationStructuresKHR, NULL, count, infos[0].type, infos[0].mode, count, infos, ranges);
    vkd3d_as_barrier(list, false);
    hr = S_OK;
done:
    while (i)
    {
        --i;
        vkd3d_free((void *)ranges[i]);
        vkd3d_free((void *)infos[i].pGeometries);
    }
    return hr;
}

/* The console builder publishes host addresses to subsequent builds while
 * recording. Give it a result before it publishes, without changing how
 * ordinary D3D12 reports an invalid command at Close. */
HRESULT vkd3d_build_as_sized(ID3D12GraphicsCommandList6 *iface,
        const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC *desc, uint64_t view_size)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    if (!desc || !list->is_recording || list->type == D3D12_COMMAND_LIST_TYPE_COPY
            || !vkd3d_as_build(list->device, &desc->Inputs, NULL, list, desc, view_size, NULL, NULL))
        return E_INVALIDARG;
    return S_OK;
}

static void STDMETHODCALLTYPE d3d12_command_list_BuildRaytracingAccelerationStructure(ID3D12GraphicsCommandList6 *iface,
        const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC *desc, UINT count,
        const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *postbuild_info_descs)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    if (!list->device->vk_info.KHR_ray_query) return;
    if (count || FAILED(vkd3d_build_as_sized(iface, desc, 0)))
        d3d12_command_list_mark_as_invalid(list, "Unsupported or invalid acceleration structure build.");
}

static void STDMETHODCALLTYPE d3d12_command_list_EmitRaytracingAccelerationStructurePostbuildInfo(
        ID3D12GraphicsCommandList6 *iface, const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *desc,
        UINT structures_count, const D3D12_GPU_VIRTUAL_ADDRESS *src_structure_data)
{
    FIXME("iface %p, desc %p, structures_count %u, src_structure_data %p stub!\n",
            iface, desc, structures_count, src_structure_data);
}

HRESULT vkd3d_clone_as(ID3D12GraphicsCommandList6 *iface,
        D3D12_GPU_VIRTUAL_ADDRESS dst_structure_data, D3D12_GPU_VIRTUAL_ADDRESS src_structure_data)
{
    VkCopyAccelerationStructureInfoKHR copy = {VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR};
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    const struct vkd3d_as_view *src;

    if (!list->device->vk_info.KHR_ray_query || !list->is_recording || list->type == D3D12_COMMAND_LIST_TYPE_COPY
            || !(src = vkd3d_as_source(list->device, src_structure_data))
            || max(dst_structure_data, src_structure_data) - min(dst_structure_data, src_structure_data) < src->size
            || !(copy.dst = vkd3d_as_view(list->device, dst_structure_data, src->size, src->type)))
        return E_INVALIDARG;
    copy.src = src->handle;
    copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR;
    vkd3d_as_barrier(list, true);
    VK_WORK(vkCmdCopyAccelerationStructureKHR, NULL, copy.mode, src->type, src->size, &copy);
    vkd3d_as_barrier(list, false);
    return S_OK;
}

static void STDMETHODCALLTYPE d3d12_command_list_CopyRaytracingAccelerationStructure(ID3D12GraphicsCommandList6 *iface,
        D3D12_GPU_VIRTUAL_ADDRESS dst_structure_data, D3D12_GPU_VIRTUAL_ADDRESS src_structure_data,
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE mode)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);

    if (!list->device->vk_info.KHR_ray_query) return;
    if (mode != D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE
            || FAILED(vkd3d_clone_as(iface, dst_structure_data, src_structure_data)))
        d3d12_command_list_mark_as_invalid(list, "Unsupported or invalid acceleration structure copy.");
}

static void STDMETHODCALLTYPE d3d12_command_list_SetPipelineState1(ID3D12GraphicsCommandList6 *iface,
        ID3D12StateObject *state_object)
{
    FIXME("iface %p, state_object %p stub!\n", iface, state_object);
}

static void STDMETHODCALLTYPE d3d12_command_list_DispatchRays(ID3D12GraphicsCommandList6 *iface,
        const D3D12_DISPATCH_RAYS_DESC *desc)
{
    FIXME("iface %p, desc %p stub!\n", iface, desc);
}

static void STDMETHODCALLTYPE d3d12_command_list_RSSetShadingRate(ID3D12GraphicsCommandList6 *iface,
        D3D12_SHADING_RATE rate, const D3D12_SHADING_RATE_COMBINER *combiners)
{
    FIXME("iface %p, rate %#x, combiners %p stub!\n", iface, rate, combiners);
}

static void STDMETHODCALLTYPE d3d12_command_list_RSSetShadingRateImage(ID3D12GraphicsCommandList6 *iface,
        ID3D12Resource *rate_image)
{
    FIXME("iface %p, rate_image %p stub!\n", iface, rate_image);
}

static void STDMETHODCALLTYPE d3d12_command_list_DispatchMesh(ID3D12GraphicsCommandList6 *iface, UINT x, UINT y, UINT z)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6(iface);
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;

    TRACE("iface %p, x %u, y %u, z %u.\n", iface, x, y, z);

    if (!list->device->vk_info.EXT_mesh_shader || !vk_procs->vkCmdDrawMeshTasksEXT)
    {
        FIXME("VK_EXT_mesh_shader is not supported by Vulkan implementation.\n");
        return;
    }

    if (!d3d12_command_list_begin_render_pass(list))
    {
        WARN("Failed to begin render pass, ignoring mesh dispatch.\n");
        return;
    }

    VK_WORK(vkCmdDrawMeshTasksEXT, list->state, x, y, z, x, y, z);
}

static const struct ID3D12GraphicsCommandList6Vtbl d3d12_command_list_vtbl =
{
    /* IUnknown methods */
    d3d12_command_list_QueryInterface,
    d3d12_command_list_AddRef,
    d3d12_command_list_Release,
    /* ID3D12Object methods */
    d3d12_command_list_GetPrivateData,
    d3d12_command_list_SetPrivateData,
    d3d12_command_list_SetPrivateDataInterface,
    d3d12_command_list_SetName,
    /* ID3D12DeviceChild methods */
    d3d12_command_list_GetDevice,
    /* ID3D12CommandList methods */
    d3d12_command_list_GetType,
    /* ID3D12GraphicsCommandList methods */
    d3d12_command_list_Close,
    d3d12_command_list_Reset,
    d3d12_command_list_ClearState,
    d3d12_command_list_DrawInstanced,
    d3d12_command_list_DrawIndexedInstanced,
    d3d12_command_list_Dispatch,
    d3d12_command_list_CopyBufferRegion,
    d3d12_command_list_CopyTextureRegion,
    d3d12_command_list_CopyResource,
    d3d12_command_list_CopyTiles,
    d3d12_command_list_ResolveSubresource,
    d3d12_command_list_IASetPrimitiveTopology,
    d3d12_command_list_RSSetViewports,
    d3d12_command_list_RSSetScissorRects,
    d3d12_command_list_OMSetBlendFactor,
    d3d12_command_list_OMSetStencilRef,
    d3d12_command_list_SetPipelineState,
    d3d12_command_list_ResourceBarrier,
    d3d12_command_list_ExecuteBundle,
    d3d12_command_list_SetDescriptorHeaps,
    d3d12_command_list_SetComputeRootSignature,
    d3d12_command_list_SetGraphicsRootSignature,
    d3d12_command_list_SetComputeRootDescriptorTable,
    d3d12_command_list_SetGraphicsRootDescriptorTable,
    d3d12_command_list_SetComputeRoot32BitConstant,
    d3d12_command_list_SetGraphicsRoot32BitConstant,
    d3d12_command_list_SetComputeRoot32BitConstants,
    d3d12_command_list_SetGraphicsRoot32BitConstants,
    d3d12_command_list_SetComputeRootConstantBufferView,
    d3d12_command_list_SetGraphicsRootConstantBufferView,
    d3d12_command_list_SetComputeRootShaderResourceView,
    d3d12_command_list_SetGraphicsRootShaderResourceView,
    d3d12_command_list_SetComputeRootUnorderedAccessView,
    d3d12_command_list_SetGraphicsRootUnorderedAccessView,
    d3d12_command_list_IASetIndexBuffer,
    d3d12_command_list_IASetVertexBuffers,
    d3d12_command_list_SOSetTargets,
    d3d12_command_list_OMSetRenderTargets,
    d3d12_command_list_ClearDepthStencilView,
    d3d12_command_list_ClearRenderTargetView,
    d3d12_command_list_ClearUnorderedAccessViewUint,
    d3d12_command_list_ClearUnorderedAccessViewFloat,
    d3d12_command_list_DiscardResource,
    d3d12_command_list_BeginQuery,
    d3d12_command_list_EndQuery,
    d3d12_command_list_ResolveQueryData,
    d3d12_command_list_SetPredication,
    d3d12_command_list_SetMarker,
    d3d12_command_list_BeginEvent,
    d3d12_command_list_EndEvent,
    d3d12_command_list_ExecuteIndirect,
    /* ID3D12GraphicsCommandList1 methods */
    d3d12_command_list_AtomicCopyBufferUINT,
    d3d12_command_list_AtomicCopyBufferUINT64,
    d3d12_command_list_OMSetDepthBounds,
    d3d12_command_list_SetSamplePositions,
    d3d12_command_list_ResolveSubresourceRegion,
    d3d12_command_list_SetViewInstanceMask,
    /* ID3D12GraphicsCommandList2 methods */
    d3d12_command_list_WriteBufferImmediate,
    /* ID3D12GraphicsCommandList3 methods */
    d3d12_command_list_SetProtectedResourceSession,
    /* ID3D12GraphicsCommandList4 methods */
    d3d12_command_list_BeginRenderPass,
    d3d12_command_list_EndRenderPass,
    d3d12_command_list_InitializeMetaCommand,
    d3d12_command_list_ExecuteMetaCommand,
    d3d12_command_list_BuildRaytracingAccelerationStructure,
    d3d12_command_list_EmitRaytracingAccelerationStructurePostbuildInfo,
    d3d12_command_list_CopyRaytracingAccelerationStructure,
    d3d12_command_list_SetPipelineState1,
    d3d12_command_list_DispatchRays,
    /* ID3D12GraphicsCommandList5 methods */
    d3d12_command_list_RSSetShadingRate,
    d3d12_command_list_RSSetShadingRateImage,
    /* ID3D12GraphicsCommandList6 methods */
    d3d12_command_list_DispatchMesh,
};

static struct d3d12_command_list *unsafe_impl_from_ID3D12CommandList(ID3D12CommandList *iface)
{
    if (!iface)
        return NULL;
    VKD3D_ASSERT(iface->lpVtbl == (struct ID3D12CommandListVtbl *)&d3d12_command_list_vtbl);
    return CONTAINING_RECORD(iface, struct d3d12_command_list, ID3D12GraphicsCommandList6_iface);
}

HRESULT vkd3d_sync_compute_shader_writes(ID3D12GraphicsCommandList *iface)
{
    const struct vkd3d_vk_device_procs *vk_procs;
    VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    struct d3d12_command_list *list;
    VkPipelineStageFlags shader_stages;

    if (!iface || iface->lpVtbl != (const ID3D12GraphicsCommandListVtbl *)&d3d12_command_list_vtbl)
        return E_INVALIDARG;
    list = unsafe_impl_from_ID3D12CommandList((ID3D12CommandList *)iface);
    if (!list->is_recording || !(list->vk_queue_flags & VK_QUEUE_COMPUTE_BIT))
        return E_INVALIDARG;

    vk_procs = &list->device->vk_procs;
    d3d12_command_list_end_current_render_pass(list);
    vk_barrier_parameters_from_d3d12_resource_state(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 0,
            NULL, list->vk_queue_flags, &list->device->vk_info, &barrier.dstAccessMask, &shader_stages, NULL,
            list->device);
    /* Finish earlier compute accesses and publish their writes to any
     * later shader, indirect draw, vertex/index input, uniform, transfer, or
     * attachment consumer on the shared queue. */
    barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    shader_stages |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    barrier.dstAccessMask |= VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT
            | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    if (list->vk_queue_flags & VK_QUEUE_GRAPHICS_BIT)
    {
        shader_stages |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
                | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        barrier.dstAccessMask |= VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT
                | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
                | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    }
    TRACE("Publishing compute writes to stages %#x on list %p.\n", shader_stages, list);
    VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            shader_stages, 0, 1, &barrier, 0, NULL, 0, NULL));
    return S_OK;
}

HRESULT vkd3d_full_memory_barrier(ID3D12GraphicsCommandList *iface)
{
    VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    const struct vkd3d_vk_device_procs *vk_procs;
    struct d3d12_command_list *list;

    if (!iface || iface->lpVtbl != (const ID3D12GraphicsCommandListVtbl *)&d3d12_command_list_vtbl)
        return E_NOINTERFACE;
    list = unsafe_impl_from_ID3D12CommandList((ID3D12CommandList *)iface);
    if (!list->is_recording)
        return E_INVALIDARG;
    vk_procs = &list->device->vk_procs;
    d3d12_command_list_end_current_render_pass(list);
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, NULL, 0, NULL));
    vkd3d_resource_list_clear(&list->rtv_resources_since_last_barrier);
    vkd3d_resource_list_clear(&list->dsv_resources_since_last_barrier);
    return S_OK;
}

HRESULT vkd3d_upload_pre_barrier(ID3D12GraphicsCommandList *iface)
{
    VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    const struct vkd3d_vk_device_procs *vk_procs;
    struct d3d12_command_list *list;

    if (!iface || iface->lpVtbl != (const ID3D12GraphicsCommandListVtbl *)&d3d12_command_list_vtbl)
        return E_NOINTERFACE;
    list = unsafe_impl_from_ID3D12CommandList((ID3D12CommandList *)iface);
    if (!list->is_recording)
        return E_INVALIDARG;
    vk_procs = &list->device->vk_procs;
    d3d12_command_list_end_current_render_pass(list);
    list->upload_pre_barrier = true;
    /* Serialize subsequent upload copies (TRANSFER_WRITE) after prior work on this queue
     * without stalling non-transfer stages or invalidating read caches across ALL_COMMANDS. */
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0, NULL, 0, NULL));
    return S_OK;
}

HRESULT vkd3d_wait_memory_barrier(ID3D12GraphicsCommandList *iface)
{
    VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    const struct vkd3d_vk_device_procs *vk_procs;
    const struct vkd3d_vulkan_info *vk_info;
    struct d3d12_command_list *list;
    VkPipelineStageFlags src_stage, dst_stage;
    VkAccessFlags src_access;
    VkQueueFlags qflags;

    if (!iface || iface->lpVtbl != (const ID3D12GraphicsCommandListVtbl *)&d3d12_command_list_vtbl)
        return E_NOINTERFACE;
    list = unsafe_impl_from_ID3D12CommandList((ID3D12CommandList *)iface);
    if (!list->is_recording)
        return E_INVALIDARG;
    vk_procs = &list->device->vk_procs;
    vk_info = &list->device->vk_info;
    qflags = list->allocator ? list->allocator->vk_queue_flags : (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT);
    d3d12_command_list_end_current_render_pass(list);

    src_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    dst_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    src_access = VK_ACCESS_TRANSFER_WRITE_BIT;
    if (qflags & VK_QUEUE_COMPUTE_BIT)
    {
        src_stage |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        dst_stage |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
        src_access |= VK_ACCESS_SHADER_WRITE_BIT;
    }
    if (qflags & VK_QUEUE_GRAPHICS_BIT)
    {
        src_stage |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        dst_stage |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT
                | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        if (vk_info->EXT_mesh_shader)
        {
            src_stage |= VK_PIPELINE_STAGE_TASK_SHADER_BIT_EXT | VK_PIPELINE_STAGE_MESH_SHADER_BIT_EXT;
            dst_stage |= VK_PIPELINE_STAGE_TASK_SHADER_BIT_EXT | VK_PIPELINE_STAGE_MESH_SHADER_BIT_EXT;
        }
        if (vk_info->geometry_shaders)
        {
            src_stage |= VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT;
            dst_stage |= VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT;
        }
        src_access |= VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
                | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    }
    barrier.srcAccessMask = src_access;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, src_stage, dst_stage, 0,
            1, &barrier, 0, NULL, 0, NULL));
    vkd3d_resource_list_clear(&list->rtv_resources_since_last_barrier);
    vkd3d_resource_list_clear(&list->dsv_resources_since_last_barrier);
    return S_OK;
}

/* Both argument clamping and domain mesh conversion can insert a compute
 * read before the native indirect fetch. Guest barriers must order that
 * read against the producer and subsequent reuse of the argument buffer.
 * The internal scratch fetch uses VKD3D_BARRIER_SYNC_DRAW_INDIRECT_ONLY. */
static bool vkd3d_indirect_uses_compute(void)
{
    static int cached = -1;
    int enabled = __atomic_load_n(&cached, __ATOMIC_RELAXED);

    if (enabled < 0)
    {
        const char *clamp = getenv("XS_INDIRECT_CLAMP");
        const char *domain = getenv("XS_TESS_MESH_1D");

        enabled = (clamp && (!strcmp(clamp, "1") || !strcmp(clamp, "2")))
                || (domain && !strcmp(domain, "1"));
        __atomic_store_n(&cached, enabled, __ATOMIC_RELAXED);
    }
    return enabled;
}

static VkPipelineStageFlags vk_stage_from_d3d12_barrier_sync(UINT32 sync, UINT32 access,
        VkQueueFlags qflags, const struct vkd3d_vulkan_info *vk_info)
{
    const UINT32 as_operations = D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE
            | D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE;
    VkPipelineStageFlags gfx_shaders = 0, stages = 0;
    UINT32 known = 0x1u | 0x2u | 0x4u | 0x8u | 0x10u | 0x20u | 0x40u | 0x80u | 0x100u
            | 0x200u | 0x400u | 0x800u | 0x1000u | 0x2000u
            | D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW | as_operations
            | VKD3D_BARRIER_SYNC_DRAW_INDIRECT_ONLY;

    if (!sync)
        return 0;
    if ((sync & 0x1u) || (sync & ~known))
        return VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

    if (sync & as_operations)
    {
        /* Without synchronization2, builds and AS copies share the build stage. */
        if (!(qflags & VK_QUEUE_COMPUTE_BIT) || !vk_info->KHR_acceleration_structure)
            return VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        stages |= VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    }

    if (qflags & VK_QUEUE_GRAPHICS_BIT)
    {
        gfx_shaders |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        if (vk_info->geometry_shaders)
            gfx_shaders |= VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT;
        if (vk_info->tessellation_shaders)
            gfx_shaders |= VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT
                    | VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT;
        if (vk_info->EXT_mesh_shader)
            gfx_shaders |= VK_PIPELINE_STAGE_TASK_SHADER_BIT_EXT | VK_PIPELINE_STAGE_MESH_SHADER_BIT_EXT;

        if (sync & 0x2u) /* DRAW */
            stages |= VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
        if (sync & 0x4u) /* INDEX_INPUT */
            stages |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
        if (sync & 0x8u) /* VERTEX_SHADING */
            stages |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | (gfx_shaders & ~VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        if (sync & 0x10u) /* PIXEL_SHADING */
            stages |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        /* Combined depth-read/SRV transitions can specify ALL_SHADING. The
         * attachment is also consumed by early and late depth tests. */
        if ((sync & D3D12_BARRIER_SYNC_DEPTH_STENCIL)
                || (access & (D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ | D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE)))
            stages |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        if (sync & 0x40u) /* RENDER_TARGET */
            stages |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        if (sync & 0x1000u) /* ALL_SHADING */
            stages |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | gfx_shaders;
        if (sync & 0x2000u) /* NON_PIXEL_SHADING */
            stages |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | (gfx_shaders & ~VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    }
    if (qflags & VK_QUEUE_COMPUTE_BIT)
    {
        if (sync & (0x80u | 0x100u | 0x1000u | 0x2000u | D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW))
            stages |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        if ((sync & D3D12_BARRIER_SYNC_EXECUTE_INDIRECT) && vkd3d_indirect_uses_compute())
            stages |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    }
    if (sync & (D3D12_BARRIER_SYNC_COPY | D3D12_BARRIER_SYNC_RESOLVE | D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW))
        stages |= VK_PIPELINE_STAGE_TRANSFER_BIT;
    if (sync & D3D12_BARRIER_SYNC_EXECUTE_INDIRECT)
    {
        stages |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
        if (vk_info->EXT_conditional_rendering && (qflags & VK_QUEUE_GRAPHICS_BIT))
            stages |= VK_PIPELINE_STAGE_CONDITIONAL_RENDERING_BIT_EXT;
    }
    if (sync & VKD3D_BARRIER_SYNC_DRAW_INDIRECT_ONLY)
        stages |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;

    return stages;
}

static VkAccessFlags vk_access_from_d3d12_barrier_access(UINT32 access, UINT32 sync,
        VkPipelineStageFlags stages, bool is_before)
{
    VkAccessFlags vk = 0;

    if (!sync || access == 0x80000000u) /* SYNC_NONE or NO_ACCESS */
        return 0;
    if (!access || (access & 0x40000000u)) /* ACCESS_COMMON */
        return is_before ? VK_ACCESS_MEMORY_WRITE_BIT : (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);

    if (access & 0x8u) /* RENDER_TARGET */
        vk |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | (is_before ? 0 : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT);
    if (access & D3D12_BARRIER_ACCESS_UNORDERED_ACCESS)
    {
        if (stages != VK_PIPELINE_STAGE_TRANSFER_BIT)
            vk |= VK_ACCESS_SHADER_WRITE_BIT | (is_before ? 0 : VK_ACCESS_SHADER_READ_BIT);
        /* Buffer clears may use vkCmdFillBuffer. Other clears dispatch a
         * compute pipeline. Either producer can reach a later UAV barrier. */
        if (sync & (D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW | D3D12_BARRIER_SYNC_ALL))
            vk |= VK_ACCESS_TRANSFER_WRITE_BIT;
    }
    if (access & 0x20u) /* DEPTH_STENCIL_WRITE */
        vk |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                | (is_before ? 0 : VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT);
    if (access & (0x400u | 0x1000u)) /* COPY_DEST | RESOLVE_DEST */
        vk |= VK_ACCESS_TRANSFER_WRITE_BIT;
    if (access & (D3D12_BARRIER_ACCESS_STREAM_OUTPUT | D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE))
        vk |= VK_ACCESS_MEMORY_WRITE_BIT;

    if (!is_before)
    {
        if (access & 0x1u) /* VERTEX_BUFFER */
            vk |= VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT;
        if (access & 0x2u) /* CONSTANT_BUFFER (may be read as SSBO in Scarlett shaders) */
            vk |= VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
        if (access & 0x4u) /* INDEX_BUFFER */
            vk |= VK_ACCESS_INDEX_READ_BIT;
        if (access & 0x40u) /* DEPTH_STENCIL_READ */
            vk |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        if (access & (0x80u | 0x10000u)) /* SHADER_RESOURCE | SHADING_RATE_SOURCE */
            vk |= VK_ACCESS_SHADER_READ_BIT;
        if (access & D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT)
        {
            vk |= VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
            if (stages & VK_PIPELINE_STAGE_CONDITIONAL_RENDERING_BIT_EXT)
                vk |= VK_ACCESS_CONDITIONAL_RENDERING_READ_BIT_EXT;
            else if (stages & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)
                vk |= VK_ACCESS_MEMORY_READ_BIT; /* Includes predication if supported. */
            if (!(sync & VKD3D_BARRIER_SYNC_DRAW_INDIRECT_ONLY)
                    && (stages & (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)))
                vk |= VK_ACCESS_SHADER_READ_BIT;
        }
        if (access & D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ)
            vk |= VK_ACCESS_MEMORY_READ_BIT;
        if (access & (0x800u | 0x2000u)) /* COPY_SOURCE | RESOLVE_SOURCE */
            vk |= VK_ACCESS_TRANSFER_READ_BIT;
    }

    return vk;
}

HRESULT vkd3d_enhanced_barrier(ID3D12GraphicsCommandList *iface,
        UINT32 mem_sync_before, UINT32 mem_sync_after,
        UINT32 mem_access_before, UINT32 mem_access_after,
        UINT32 image_count, const struct vkd3d_enhanced_image_barrier *images)
{
    const struct vkd3d_vk_device_procs *vk_procs;
    const struct vkd3d_vulkan_info *vk_info;
    struct d3d12_command_list *list;
    VkPipelineStageFlags src_stage = 0, dst_stage = 0;
    VkMemoryBarrier mem_barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    VkImageMemoryBarrier img_barriers[64];
    UINT32 out_imgs = 0, i;
    bool has_mem = false;

    if (!iface || iface->lpVtbl != (const ID3D12GraphicsCommandListVtbl *)&d3d12_command_list_vtbl)
        return E_NOINTERFACE;
    list = unsafe_impl_from_ID3D12CommandList((ID3D12CommandList *)iface);
    if (!list->is_recording)
        return E_INVALIDARG;
    if (!mem_sync_before && !mem_sync_after && !image_count)
        return S_OK;

    vk_procs = &list->device->vk_procs;
    vk_info = &list->device->vk_info;

    if (mem_sync_before && mem_sync_after)
    {
        VkPipelineStageFlags ms = vk_stage_from_d3d12_barrier_sync(mem_sync_before, mem_access_before, list->vk_queue_flags, vk_info);
        VkPipelineStageFlags md = vk_stage_from_d3d12_barrier_sync(mem_sync_after, mem_access_after, list->vk_queue_flags, vk_info);
        if (ms && md)
        {
            src_stage |= ms;
            dst_stage |= md;
            mem_barrier.srcAccessMask = vk_access_from_d3d12_barrier_access(mem_access_before, mem_sync_before, ms, true);
            if (!mem_barrier.srcAccessMask)
            {
                /* Writes made available by an earlier barrier may still need
                 * visibility to another reader. Keep those destinations even
                 * when folded together with an execution-only WAR barrier. */
                mem_access_after &= D3D12_BARRIER_ACCESS_VERTEX_BUFFER | D3D12_BARRIER_ACCESS_CONSTANT_BUFFER
                        | D3D12_BARRIER_ACCESS_INDEX_BUFFER | D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ
                        | D3D12_BARRIER_ACCESS_SHADER_RESOURCE | D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT
                        | D3D12_BARRIER_ACCESS_COPY_SOURCE | D3D12_BARRIER_ACCESS_RESOLVE_SOURCE
                        | D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ
                        | D3D12_BARRIER_ACCESS_SHADING_RATE_SOURCE;
                if (!mem_access_after || mem_access_before == D3D12_BARRIER_ACCESS_NO_ACCESS)
                    mem_access_after = D3D12_BARRIER_ACCESS_NO_ACCESS;
            }
            mem_barrier.dstAccessMask = vk_access_from_d3d12_barrier_access(mem_access_after, mem_sync_after, md, false);
            has_mem = mem_barrier.srcAccessMask || mem_barrier.dstAccessMask;
        }
    }

    for (i = 0; i < image_count && out_imgs < ARRAY_SIZE(img_barriers); ++i)
    {
        const struct vkd3d_enhanced_image_barrier *ib = &images[i];
        struct d3d12_resource *res = unsafe_impl_from_ID3D12Resource(ib->resource);
        VkAccessFlags dummy_a;
        VkPipelineStageFlags dummy_s, isrc, idst;
        VkImageLayout old_lay = VK_IMAGE_LAYOUT_GENERAL, new_lay = VK_IMAGE_LAYOUT_GENERAL;
        VkImageMemoryBarrier *vb;

        if (!res || d3d12_resource_is_buffer(res))
            continue;
        vk_barrier_parameters_from_d3d12_resource_state(ib->layout_state_before, 0,
                res, list->vk_queue_flags, vk_info, &dummy_a, &dummy_s, &old_lay, list->device);
        vk_barrier_parameters_from_d3d12_resource_state(ib->layout_state_after, 0,
                res, list->vk_queue_flags, vk_info, &dummy_a, &dummy_s, &new_lay, list->device);

        {
            VkAccessFlags img_src_access;

            isrc = vk_stage_from_d3d12_barrier_sync(ib->sync_before, ib->access_before, list->vk_queue_flags, vk_info);
            idst = vk_stage_from_d3d12_barrier_sync(ib->sync_after, ib->access_after, list->vk_queue_flags, vk_info);
            img_src_access = vk_access_from_d3d12_barrier_access(ib->access_before, ib->sync_before, isrc, true);
            if (old_lay == new_lay && !img_src_access)
            {
                /* Read-before-write still needs execution ordering when
                 * distinct guest states use the same host layout. */
                if (isrc && idst && ib->access_before != D3D12_BARRIER_ACCESS_NO_ACCESS
                        && vk_access_from_d3d12_barrier_access(ib->access_after, ib->sync_after, idst, true))
                {
                    src_stage |= isrc;
                    dst_stage |= idst;
                }
                continue;
            }
            src_stage |= isrc ? isrc : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
            dst_stage |= idst ? idst : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;

            d3d12_command_list_track_resource_usage(list, res);
            vb = &img_barriers[out_imgs++];
            vb->sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            vb->pNext = NULL;
            vb->srcAccessMask = img_src_access;
            vb->dstAccessMask = (old_lay != new_lay || img_src_access)
                    ? vk_access_from_d3d12_barrier_access(ib->access_after, ib->sync_after, idst, false) : 0;
        }
        vb->oldLayout = old_lay;
        vb->newLayout = new_lay;
        vb->srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        vb->dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        vb->image = res->u.vk_image;
        vb->subresourceRange.aspectMask = res->format->vk_aspect_mask;
        if (ib->subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
        {
            vb->subresourceRange.baseMipLevel = 0;
            vb->subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
            vb->subresourceRange.baseArrayLayer = 0;
            vb->subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
        }
        else
        {
            vb->subresourceRange.baseMipLevel = ib->subresource % res->desc.MipLevels;
            vb->subresourceRange.levelCount = 1;
            vb->subresourceRange.baseArrayLayer = ib->subresource / res->desc.MipLevels;
            vb->subresourceRange.layerCount = 1;
        }
    }

    if (!src_stage && !dst_stage && !out_imgs)
        return S_OK;
    if (!src_stage) src_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    if (!dst_stage) dst_stage = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;

    d3d12_command_list_end_current_render_pass(list);
    VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, src_stage, dst_stage, 0,
            has_mem ? 1 : 0, has_mem ? &mem_barrier : NULL,
            0, NULL, out_imgs, out_imgs ? img_barriers : NULL));
    if (has_mem)
    {
        const VkPipelineStageFlags color_stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
                | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        const VkPipelineStageFlags ds_stages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
                | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        if ((src_stage & color_stages) && (dst_stage & color_stages)
                && (mem_barrier.srcAccessMask & (VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT))
                && ((mem_barrier.dstAccessMask & (VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT))
                    == (VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT)
                    || (mem_barrier.dstAccessMask & (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT))
                    == (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT)))
            vkd3d_resource_list_clear(&list->rtv_resources_since_last_barrier);
        if ((src_stage & ds_stages) && (dst_stage & ds_stages)
                && (mem_barrier.srcAccessMask & (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT))
                && ((mem_barrier.dstAccessMask & (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT))
                    == (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT)
                    || (mem_barrier.dstAccessMask & (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT))
                    == (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT)))
            vkd3d_resource_list_clear(&list->dsv_resources_since_last_barrier);
    }
    return S_OK;
}

HRESULT vkd3d_copy_buffer_regions(ID3D12GraphicsCommandList *iface, ID3D12Resource *dst,
        ID3D12Resource *src, unsigned int count, const VkBufferCopy *regions)
{
    const struct vkd3d_vk_device_procs *vk_procs;
    struct d3d12_resource *dst_resource, *src_resource;
    struct d3d12_command_list *list;
    VkBufferCopy *adjusted = NULL;
    unsigned int i;

    if (!iface || iface->lpVtbl != (const ID3D12GraphicsCommandListVtbl *)&d3d12_command_list_vtbl)
        return E_NOINTERFACE;
    list = unsafe_impl_from_ID3D12CommandList((ID3D12CommandList *)iface);
    if (!list->is_recording || !count || !regions || !dst || !src || dst == src)
        return E_INVALIDARG;
    dst_resource = unsafe_impl_from_ID3D12Resource(dst);
    src_resource = unsafe_impl_from_ID3D12Resource(src);
    if (!d3d12_resource_is_buffer(dst_resource) || !d3d12_resource_is_buffer(src_resource)
            || dst_resource->heap == src_resource->heap)
        return E_INVALIDARG;

    if (dst_resource->buffer_offset || src_resource->buffer_offset)
    {
        if (!(adjusted = vkd3d_calloc(count, sizeof(*adjusted))))
            return E_OUTOFMEMORY;
        for (i = 0; i < count; ++i)
        {
            adjusted[i] = regions[i];
            adjusted[i].srcOffset += src_resource->buffer_offset;
            adjusted[i].dstOffset += dst_resource->buffer_offset;
        }
        regions = adjusted;
    }

    d3d12_command_list_track_resource_usage(list, dst_resource);
    d3d12_command_list_track_resource_usage(list, src_resource);
    d3d12_command_list_end_current_render_pass(list);
    vk_procs = &list->device->vk_procs;
    VK_WORK(vkCmdCopyBuffer, NULL, count, 0, 0,
            src_resource->u.vk_buffer, dst_resource->u.vk_buffer, count, regions);
    if (vkd3d_xfer_diag_on())
    {
        unsigned int xi;
        LONG64 xb = 0;
        for (xi = 0; xi < count; ++xi)
        {
            xb += regions[xi].size;
            __atomic_add_fetch(&vkd3d_xfer_diag.reg_hist[vkd3d_sz_bucket(regions[xi].size)], 1, __ATOMIC_RELAXED);
        }
        __atomic_add_fetch(&vkd3d_xfer_diag.cpy_reg_n, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&vkd3d_xfer_diag.cpy_reg_r, count, __ATOMIC_RELAXED);
        __atomic_add_fetch(&vkd3d_xfer_diag.cpy_reg_b, xb, __ATOMIC_RELAXED);
        vkd3d_xfer_diag_op(list->vk_command_buffer, "REG", count, xb, 0);
    }
    if (adjusted)
        vkd3d_free(adjusted);
    return S_OK;
}

HRESULT vkd3d_copy_texture_upload_rows(ID3D12GraphicsCommandList *iface, unsigned int count,
        const struct vkd3d_texture_upload_region *regions, const unsigned int *destination_rows)
{
    const struct vkd3d_vk_device_procs *vk_procs;
    VkImageMemoryBarrier barriers[VKD3D_TEXTURE_UPLOAD_BATCH_SIZE];
    VkBufferImageCopy copies[VKD3D_TEXTURE_UPLOAD_BATCH_SIZE];
    struct
    {
        struct d3d12_resource *dst, *src;
        unsigned int first;
    } commands[VKD3D_TEXTURE_UPLOAD_BATCH_SIZE];
    struct d3d12_resource *dst = NULL, *src = NULL;
    const struct vkd3d_format *format = NULL;
    struct d3d12_command_list *list;
    unsigned int i, subresources = 0, barrier_count = 0, command_count = 0;
    VkPipelineStageFlags src_stages = 0;
    DXGI_FORMAT dxgi_format = DXGI_FORMAT_UNKNOWN;

    if (!iface || iface->lpVtbl != (const ID3D12GraphicsCommandListVtbl *)&d3d12_command_list_vtbl)
        return E_NOINTERFACE;
    list = unsafe_impl_from_ID3D12CommandList((ID3D12CommandList *)iface);
    if (!list->is_recording || !count || count > ARRAY_SIZE(copies) || !regions)
        return E_INVALIDARG;
    if (destination_rows && list->type != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return E_INVALIDARG;

    for (i = 0; i < count; ++i)
    {
        const struct vkd3d_texture_upload_region *region = &regions[i];
        unsigned int dst_y = destination_rows ? destination_rows[i] : 0;
        bool new_dst = !i || region->dst != regions[i - 1].dst;
        bool new_src = !i || region->src != regions[i - 1].src;

        if (new_dst)
        {
            VkPipelineStageFlags stages;
            VkAccessFlags access;
            VkImageLayout layout;

            dst = unsafe_impl_from_ID3D12Resource(region->dst);
            if (!dst || !d3d12_resource_is_texture(dst) || dst->device != list->device
                    || dst->format->vk_aspect_mask != VK_IMAGE_ASPECT_COLOR_BIT)
                return E_INVALIDARG;
            dxgi_format = region->footprint.Footprint.Format;
            format = vkd3d_format_from_d3d12_resource_desc(list->device, &dst->desc, dxgi_format);
            if (!format || format->is_emulated || format->vk_aspect_mask != VK_IMAGE_ASPECT_COLOR_BIT)
                return E_INVALIDARG;
            subresources = d3d12_resource_desc_get_sub_resource_count(&dst->desc);
            if (region->dst_state != D3D12_RESOURCE_STATE_COPY_DEST)
            {
                if (!is_valid_resource_state(region->dst_state)
                        || !vk_barrier_parameters_from_d3d12_resource_state(region->dst_state, 0, dst,
                                list->vk_queue_flags, &list->device->vk_info, &access, &stages, &layout, list->device)
                        || !stages || layout == VK_IMAGE_LAYOUT_UNDEFINED)
                    return E_INVALIDARG;
                barriers[barrier_count++] = (VkImageMemoryBarrier){VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
                        access, VK_ACCESS_TRANSFER_WRITE_BIT, layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, dst->u.vk_image,
                        {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
                src_stages |= stages;
            }
        }
        if (new_src)
        {
            src = unsafe_impl_from_ID3D12Resource(region->src);
            if (!src || !d3d12_resource_is_buffer(src) || src->device != list->device)
                return E_INVALIDARG;
        }
        if (region->footprint.Footprint.Format != dxgi_format || region->subresource >= subresources || src->heap == dst->heap)
            return E_INVALIDARG;
        if (!new_dst && region->subresource <= regions[i - 1].subresource)
        {
            if (region->subresource < regions[i - 1].subresource || !destination_rows
                    || dst_y < destination_rows[i - 1]
                    || dst_y - destination_rows[i - 1] < regions[i - 1].footprint.Footprint.Height)
                return E_INVALIDARG;
        }
        if (destination_rows)
        {
            unsigned int height = d3d12_resource_desc_get_height(&dst->desc, region->subresource % dst->desc.MipLevels);

            if (dst_y >= height || dst_y % format->block_height || !region->footprint.Footprint.Height
                    || region->footprint.Footprint.Height % format->block_height)
                return E_INVALIDARG;
        }
        vk_buffer_image_copy_from_d3d12(&copies[i], &region->footprint, region->subresource,
                &dst->desc, format, NULL, 0, dst_y, 0);
        copies[i].bufferOffset += src->buffer_offset;
        if (new_dst || new_src)
        {
            commands[command_count].dst = dst;
            commands[command_count].src = src;
            commands[command_count++].first = i;
        }
    }

    for (i = 0; i < command_count; ++i)
    {
        if (!i || commands[i].dst != commands[i - 1].dst)
            d3d12_command_list_track_resource_usage(list, commands[i].dst);
        if (!i || commands[i].src != commands[i - 1].src)
            d3d12_command_list_track_resource_usage(list, commands[i].src);
    }
    d3d12_command_list_end_current_render_pass(list);
    vk_procs = &list->device->vk_procs;
    if (barrier_count)
        VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, src_stages, VK_PIPELINE_STAGE_TRANSFER_BIT,
                0, 0, NULL, 0, NULL, barrier_count, barriers));
    for (i = 0; i < command_count; ++i)
    {
        unsigned int first = commands[i].first, end = i + 1 < command_count ? commands[i + 1].first : count;

        VK_WORK(vkCmdCopyBufferToImage, NULL, end - first, 0, 0,
                commands[i].src->u.vk_buffer, commands[i].dst->u.vk_image,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, end - first, copies + first);
        if (vkd3d_xfer_diag_on())
        {
            __atomic_add_fetch(&vkd3d_xfer_diag.cpy_rows_n, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&vkd3d_xfer_diag.cpy_rows_r, end - first, __ATOMIC_RELAXED);
            vkd3d_xfer_diag_op(list->vk_command_buffer, "ROWS", end - first, copies[first].imageExtent.width, copies[first].imageExtent.height);
        }
    }
    for (i = 0; i < barrier_count; ++i)
    {
        barriers[i].dstAccessMask = barriers[i].srcAccessMask;
        barriers[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barriers[i].newLayout = barriers[i].oldLayout;
        barriers[i].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    }
    if (barrier_count)
        VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, src_stages,
                0, 0, NULL, 0, NULL, barrier_count, barriers));
    TRACE("Copied %u texture subresources in %u commands with %u image transitions in each direction.\n",
            count, command_count, barrier_count);
    return S_OK;
}

HRESULT vkd3d_copy_texture_uploads(ID3D12GraphicsCommandList *iface, unsigned int count,
        const struct vkd3d_texture_upload_region *regions)
{
    return vkd3d_copy_texture_upload_rows(iface, count, regions, NULL);
}

HRESULT vkd3d_publish_buffer_uploads(ID3D12GraphicsCommandList *iface, unsigned int count,
        ID3D12Resource *const *buffers)
{
    VkBufferMemoryBarrier barriers[VKD3D_BUFFER_UPLOAD_BATCH_SIZE];
    VkPipelineStageFlags src_stage = VK_PIPELINE_STAGE_TRANSFER_BIT, dst_stage, uav_stage;
    VkAccessFlags src_access = VK_ACCESS_TRANSFER_WRITE_BIT, dst_access, uav_access;
    const struct vkd3d_vk_device_procs *vk_procs;
    struct d3d12_command_list *list;
    D3D12_RESOURCE_STATES state;
    unsigned int i;

    if (!iface || iface->lpVtbl != (const ID3D12GraphicsCommandListVtbl *)&d3d12_command_list_vtbl)
        return E_NOINTERFACE;
    list = unsafe_impl_from_ID3D12CommandList((ID3D12CommandList *)iface);
    if (!list->is_recording || !count || count > ARRAY_SIZE(barriers) || !buffers)
        return E_INVALIDARG;
    switch (list->type)
    {
        case D3D12_COMMAND_LIST_TYPE_DIRECT: state = D3D12_RESOURCE_STATE_GENERIC_READ; break;
        case D3D12_COMMAND_LIST_TYPE_COMPUTE: state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS; break;
        case D3D12_COMMAND_LIST_TYPE_COPY: state = D3D12_RESOURCE_STATE_COPY_SOURCE; break;
        default: return E_INVALIDARG;
    }
    vk_barrier_parameters_from_d3d12_resource_state(state, 0, NULL, list->vk_queue_flags,
            &list->device->vk_info, &dst_access, &dst_stage, NULL, list->device);
    if (list->type == D3D12_COMMAND_LIST_TYPE_DIRECT)
    {
        vk_barrier_parameters_from_d3d12_resource_state(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 0, NULL,
                list->vk_queue_flags, &list->device->vk_info, &uav_access, &uav_stage, NULL, list->device);
        src_stage |= uav_stage;
        dst_stage |= uav_stage;
        src_access |= uav_access;
        dst_access |= uav_access;
    }
    else if (list->type == D3D12_COMMAND_LIST_TYPE_COMPUTE)
    {
        /* Compute queues can also consume the upload with buffer copies. */
        dst_stage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
        dst_access |= VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    }
    for (i = 0; i < count; ++i)
    {
        const struct d3d12_resource *resource = unsafe_impl_from_ID3D12Resource(buffers[i]);

        if (!resource || resource->device != list->device || !d3d12_resource_is_buffer(resource)
                || (resource->flags & VKD3D_RESOURCE_SPARSE_BUFFER))
            return E_INVALIDARG;
        barriers[i] = (VkBufferMemoryBarrier){VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, NULL, src_access, dst_access,
                VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, resource->u.vk_buffer, 0, VK_WHOLE_SIZE};
    }

    /* Copy recording already tracks these buffer resources. There are no
     * consumers between the copies and this shared visibility point. */
    d3d12_command_list_end_current_render_pass(list);
    vk_procs = &list->device->vk_procs;
    TRACE("Publishing %u buffer uploads on list %p.\n", count, list);
    VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, src_stage, dst_stage, 0, 0, NULL, count, barriers, 0, NULL));
    return S_OK;
}

static HRESULT vkd3d_dispatch_buffer_upload_format(ID3D12GraphicsCommandList *iface, ID3D12RootSignature *root,
        ID3D12PipelineState *pipeline, unsigned int blocks, const struct vkd3d_raw_buffer_range *ranges,
        bool vector, DXGI_FORMAT index_format, bool linear)
{
    static const D3D12_ROOT_PARAMETER_TYPE types[] =
    {
        D3D12_ROOT_PARAMETER_TYPE_SRV, D3D12_ROOT_PARAMETER_TYPE_UAV, D3D12_ROOT_PARAMETER_TYPE_SRV,
    };
    VkBufferMemoryBarrier before, after;
    const struct d3d12_root_signature *signature;
    const struct d3d12_pipeline_state *state;
    const struct vkd3d_vk_device_procs *vk_procs;
    VkWriteDescriptorSet writes[ARRAY_SIZE(types)];
    struct d3d12_resource *resources[ARRAY_SIZE(types)];
    VkBufferView views[ARRAY_SIZE(types)];
    struct d3d12_command_list *list;
    unsigned int i, view_count = linear ? 2 : ARRAY_SIZE(types), blocks_per_group = linear ? 64 : vector ? 16 : 4;

    if (!iface || iface->lpVtbl != (const ID3D12GraphicsCommandListVtbl *)&d3d12_command_list_vtbl)
        return E_NOINTERFACE;
    list = unsafe_impl_from_ID3D12CommandList((ID3D12CommandList *)iface);
    if (!list->is_recording || !(list->vk_queue_flags & VK_QUEUE_COMPUTE_BIT)
            || !list->device->vk_info.KHR_push_descriptor || !root || !pipeline || !blocks || !ranges)
        return E_INVALIDARG;
    if ((blocks - 1) / blocks_per_group >= list->device->vk_info.device_limits.maxComputeWorkGroupCount[0]
            || (linear ? (uint64_t)blocks * 4 + VKD3D_DEFERRED_COPY_HEADER_SIZE > ranges[0].size
                       : (uint64_t)blocks * 8 > ranges[2].size))
        return E_INVALIDARG;
    signature = unsafe_impl_from_ID3D12RootSignature(root);
    state = unsafe_impl_from_ID3D12PipelineState(pipeline);
    if (signature->device != list->device || !signature->internal_compute_only
            || signature->parameter_count != view_count + 1
            || signature->parameters[0].parameter_type != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS
            || !d3d12_pipeline_state_is_compute(state) || state->device != list->device)
        return E_INVALIDARG;
    for (i = 0; i < view_count; ++i)
    {
        const struct d3d12_root_parameter *parameter = &signature->parameters[i + 1];
        const struct vkd3d_raw_buffer_range *range = &ranges[i];
        DXGI_FORMAT format = i == 2 ? index_format : vector ? DXGI_FORMAT_R32G32B32A32_UINT : DXGI_FORMAT_R32_UINT;
        struct vkd3d_raw_buffer_view view;

        resources[i] = unsafe_impl_from_ID3D12Resource(range->resource);
        if (!resources[i] || resources[i]->device != list->device || !d3d12_resource_is_buffer(resources[i])
                || (resources[i]->flags & VKD3D_RESOURCE_SPARSE_BUFFER)
                || parameter->parameter_type != types[i] || parameter->u.descriptor.set
                || parameter->u.descriptor.binding != i || range->offset > resources[i]->desc.Width
                || range->size > resources[i]->desc.Width - range->offset
                || (i == 1 && !(resources[i]->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
            return E_INVALIDARG;
        view.buffer = resources[i]->u.vk_buffer;
        view.offset = resources[i]->buffer_offset + range->offset;
        view.range = range->size;
        view.serial = d3d12_resource_get_buffer_view_serial(resources[i]);
        if ((format == DXGI_FORMAT_R32_UINT && !vkd3d_supports_raw_buffer_srv_range(
                (ID3D12Device *)&list->device->ID3D12Device9_iface, view.offset, view.range))
                || !d3d12_command_allocator_get_buffer_view(list->allocator, &view, format, &views[i]))
            return E_FAIL;
        vk_write_descriptor_set_from_root_descriptor(&writes[i], parameter, NULL, &views[i], NULL);
    }
    if (resources[1]->heap == resources[0]->heap || (!linear && resources[1]->heap == resources[2]->heap))
        return E_INVALIDARG;

    vk_procs = &list->device->vk_procs;
    ID3D12GraphicsCommandList_SetComputeRootSignature(iface, root);
    ID3D12GraphicsCommandList_SetPipelineState(iface, pipeline);
    if (!d3d12_command_list_update_compute_state(list))
        return E_FAIL;
    for (i = 0; i < view_count; ++i)
        d3d12_command_list_track_resource_usage(list, resources[i]);
    /* Scope upload scatter synchronization to the destination buffer instead of
     * stalling all unrelated GPU work across the queue. Include all graphics
     * and indirect stages/accesses on graphics-capable lists so subsequent
     * draws/dispatches never race with scatter writes (and scatter never
     * overwrites buffers still being read by prior draws). */
    before.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    before.pNext = NULL;
    before.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT
            | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT
            | VK_ACCESS_UNIFORM_READ_BIT
            | ((list->vk_queue_flags & VK_QUEUE_GRAPHICS_BIT)
                ? (VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT
                    | VK_ACCESS_INDIRECT_COMMAND_READ_BIT)
                : VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
    before.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    before.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    before.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    before.buffer = resources[1]->u.vk_buffer;
    before.offset = resources[1]->buffer_offset + ranges[1].offset;
    before.size = ranges[1].size;
    after = before;
    after.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    after.dstAccessMask = before.srcAccessMask;
    {
        VkPipelineStageFlags rw_stages = VK_PIPELINE_STAGE_TRANSFER_BIT
                | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT
                | ((list->vk_queue_flags & VK_QUEUE_GRAPHICS_BIT) ? VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT : 0);

        VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, rw_stages,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 1, &before, 0, NULL));
        ID3D12GraphicsCommandList_SetComputeRoot32BitConstant(iface, 0, blocks, 0);
        VK_CALL(vkCmdPushDescriptorSetKHR(list->vk_command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                signature->vk_pipeline_layout, 0, view_count, writes));
        VK_WORK(vkCmdDispatch, NULL, (blocks - 1) / blocks_per_group + 1, 1, 1,
                (blocks - 1) / blocks_per_group + 1, 1, 1);
        VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                rw_stages, 0, 0, NULL, 1, &after, 0, NULL));
    }
    return S_OK;
}

HRESULT vkd3d_dispatch_buffer_upload(ID3D12GraphicsCommandList *list, ID3D12RootSignature *root,
        ID3D12PipelineState *pipeline, unsigned int blocks, const struct vkd3d_raw_buffer_range *ranges)
{
    return vkd3d_dispatch_buffer_upload_format(list, root, pipeline, blocks, ranges, false, DXGI_FORMAT_R32_UINT, false);
}

HRESULT vkd3d_dispatch_vector_buffer_upload(ID3D12GraphicsCommandList *list, ID3D12RootSignature *root,
        ID3D12PipelineState *pipeline, unsigned int blocks, const struct vkd3d_raw_buffer_range *ranges)
{
    return vkd3d_dispatch_buffer_upload_format(list, root, pipeline, blocks, ranges, true, DXGI_FORMAT_R32_UINT, false);
}

HRESULT vkd3d_dispatch_vector_buffer_upload_pairs(ID3D12GraphicsCommandList *list, ID3D12RootSignature *root,
        ID3D12PipelineState *pipeline, unsigned int blocks, const struct vkd3d_raw_buffer_range *ranges)
{
    return vkd3d_dispatch_buffer_upload_format(list, root, pipeline, blocks, ranges, true, DXGI_FORMAT_R32G32_UINT, false);
}

HRESULT vkd3d_dispatch_linear_buffer_upload(ID3D12GraphicsCommandList *list, ID3D12RootSignature *root,
        ID3D12PipelineState *pipeline, unsigned int words, const struct vkd3d_raw_buffer_range *ranges)
{
    return vkd3d_dispatch_buffer_upload_format(list, root, pipeline, words, ranges, false, DXGI_FORMAT_R32_UINT, true);
}

static struct d3d12_command_list *vkd3d_get_indirect_copy_list(ID3D12GraphicsCommandList *iface)
{
    struct d3d12_command_list *list;

    if (!iface || iface->lpVtbl != (const ID3D12GraphicsCommandListVtbl *)&d3d12_command_list_vtbl)
        return NULL;
    list = unsafe_impl_from_ID3D12CommandList((ID3D12CommandList *)iface);
    return list->is_recording && (list->vk_queue_flags & list->device->vk_info.indirect_copy_queues) ? list : NULL;
}

unsigned int vkd3d_indirect_zero_buffer_arguments_size(ID3D12GraphicsCommandList *iface, unsigned int count)
{
    if (!count || count > VKD3D_INDIRECT_ZERO_MAX_RANGES || !vkd3d_get_indirect_copy_list(iface))
        return 0;
    return count * sizeof(VkCopyMemoryIndirectCommandKHR);
}

static VkDeviceAddress vkd3d_get_bound_buffer_address(struct d3d12_device *device,
        struct d3d12_resource *resource)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    VkBufferDeviceAddressInfo info = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    VkDeviceAddress address;

    if (!resource || resource->device != device || !d3d12_resource_is_buffer(resource)
            || !resource->heap || !resource->heap->vk_memory || resource->host_allocation
            || (resource->flags & (VKD3D_RESOURCE_EXTERNAL | VKD3D_RESOURCE_SPARSE_BUFFER)))
        return 0;
    /* A fully bound, non-sparse VkBuffer keeps its address for its lifetime.
     * Concurrent first readers may query it independently. */
    if ((address = __atomic_load_n(&resource->bound_buffer_address, __ATOMIC_RELAXED)))
        return address;
    info.buffer = resource->u.vk_buffer;
    address = VK_CALL(vkGetBufferDeviceAddressKHR(device->vk_device, &info));
    if (address)
    {
        address += resource->buffer_offset;
        __atomic_store_n(&resource->bound_buffer_address, address, __ATOMIC_RELAXED);
    }
    return address;
}

VkDeviceAddress vkd3d_get_bound_buffer_address_ext(struct d3d12_device *device,
        struct d3d12_resource *resource)
{
    return vkd3d_get_bound_buffer_address(device, resource);
}

static bool d3d12_command_allocator_retain_mesh_address(struct d3d12_command_allocator *allocator,
        struct d3d12_resource *resource)
{
    uintptr_t hash = ((uintptr_t)resource >> 4) ^ ((uintptr_t)resource >> 12);
    unsigned int slot = hash % ARRAY_SIZE(allocator->mesh_batch_address_resources);
    ID3D12Resource *iface = (ID3D12Resource *)&resource->ID3D12Resource2_iface;

    if (allocator->mesh_batch_address_resources[slot] == resource) return true;
    if (!vkd3d_array_reserve((void **)&allocator->indirect_copy_resources, &allocator->indirect_copy_resources_size,
            allocator->indirect_copy_resource_count + 1, sizeof(*allocator->indirect_copy_resources)))
        return false;
    vkd3d_resource_incref(iface);
    allocator->indirect_copy_resources[allocator->indirect_copy_resource_count++] = iface;
    allocator->mesh_batch_address_resources[slot] = resource;
    return true;
}

static HRESULT d3d12_command_list_get_mesh_address(struct d3d12_command_list *list,
        UINT64 va, UINT record_size, bool ssbo, UINT *record)
{
    struct d3d12_device *device = list->device;
    struct d3d12_resource *resource;
    VkDeviceAddress address;
    UINT64 offset, extent;

    if (!list->is_recording || !list->allocator || !device->vk_info.mesh_batch_addresses || !record)
        return E_INVALIDARG;
    if (!va && !record_size)
    {
        memset(record, 0, WINE_D3D12_MESH_BATCH_ADDRESS_DWORDS * sizeof(*record));
        return S_OK;
    }
    if (!va || (va & 3) || !(resource = vkd3d_gpu_va_allocator_dereference(&device->gpu_va_allocator, va))
            || !(address = vkd3d_get_bound_buffer_address(device, resource)))
        return E_INVALIDARG;
    offset = va - resource->gpu_address;
    if (offset >= resource->desc.Width || address > UINT64_MAX - offset || ((address + offset) & 3))
        return E_INVALIDARG;
    extent = resource->desc.Width - offset;
    if (record_size)
    {
        if (extent < record_size) return E_INVALIDARG;
    }
    else if (ssbo)
    {
        /* Use the same byte range as the ordinary storage-buffer root.
         * Decline misaligned views instead of rebasing the physical load. */
        if (!device->vk_info.scarlett_ssbo_srv || extent < 4 || ((resource->buffer_offset + offset) & 15))
            return E_INVALIDARG;
        extent = min(extent, device->vk_info.device_limits.maxStorageBufferRange);
    }
    else
    {
        /* Match the visible tail and alignment of the counted raw SRV. */
        if (extent < 4 || !vkd3d_supports_raw_buffer_srv_range((ID3D12Device *)&device->ID3D12Device9_iface,
                resource->buffer_offset + offset, 4)) return E_INVALIDARG;
        extent = min(extent, (UINT64)device->vk_info.device_limits.maxTexelBufferElements * 4);
    }
    if (!d3d12_command_allocator_retain_mesh_address(list->allocator, resource)) return E_OUTOFMEMORY;
    address += offset;
    record[0] = address;
    record[1] = address >> 32;
    if (!record_size) record[2] = extent / 4;
    return S_OK;
}

HRESULT vkd3d_get_mesh_batch_address(ID3D12GraphicsCommandList *iface, UINT64 va, UINT *record)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6((ID3D12GraphicsCommandList6 *)iface);

    return d3d12_command_list_get_mesh_address(list, va, 0, false, record);
}

HRESULT vkd3d_get_mesh_batch_ssbo_address(ID3D12GraphicsCommandList *iface, UINT64 va, UINT *record)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6((ID3D12GraphicsCommandList6 *)iface);

    return d3d12_command_list_get_mesh_address(list, va, 0, true, record);
}

HRESULT vkd3d_bind_mesh_address_batch(ID3D12GraphicsCommandList *iface, UINT64 records_va, UINT record_size)
{
    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList6((ID3D12GraphicsCommandList6 *)iface);
    const struct d3d12_root_signature *root = list->pipeline_bindings[VKD3D_PIPELINE_BIND_POINT_GRAPHICS].root_signature;
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    UINT address[2];
    HRESULT hr;

    if (!root || root->mesh_batch_address_offset == UINT_MAX || !record_size || (record_size & 3))
        return E_INVALIDARG;
    if (FAILED(hr = d3d12_command_list_get_mesh_address(list, records_va, record_size, false, address))) return hr;
    VK_CALL(vkCmdPushConstants(list->vk_command_buffer, root->vk_pipeline_layout,
            root->push_constant_ranges[0].stageFlags, root->mesh_batch_address_offset, sizeof(address), address));
    TRACE("Bound mesh address batch.\n");
    return S_OK;
}

static void vkd3d_record_indirect_buffer_copy(struct d3d12_command_list *list,
        VkDeviceAddress address, unsigned int count)
{
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    const unsigned int stride = sizeof(VkCopyMemoryIndirectCommandKHR);

    if (vkd3d_xfer_diag_on()) { __atomic_add_fetch(&vkd3d_xfer_diag.indir_n, 1, __ATOMIC_RELAXED); __atomic_add_fetch(&vkd3d_xfer_diag.indir_c, count, __ATOMIC_RELAXED); }
    if (list->device->vk_info.KHR_copy_memory_indirect)
    {
        const VkCopyMemoryIndirectInfoKHR info = {VK_STRUCTURE_TYPE_COPY_MEMORY_INDIRECT_INFO_KHR,
                NULL, 0, 0, count, {address, count * stride, stride}};

        VK_WORK(vkCmdCopyMemoryIndirectKHR, NULL, address, count, stride, &info);
    }
    else
    {
        VK_WORK(vkCmdCopyMemoryIndirectNV, NULL, address, count, stride, address, count, stride);
    }
}

struct vkd3d_volatile_clear_arguments
{
    VkDispatchIndirectCommand dispatch;
    uint32_t padding;
    VkCopyMemoryIndirectCommandKHR copies[VKD3D_VOLATILE_CLEAR_MAX_RANGES];
};

unsigned int vkd3d_volatile_buffer_clear_scratch_size(ID3D12GraphicsCommandList *iface, unsigned int count)
{
    const struct d3d12_command_list *list;
    if (!count || count > VKD3D_VOLATILE_CLEAR_MAX_RANGES || !(list = vkd3d_get_indirect_copy_list(iface))
            || !list->device->null_resources.clear_source_address
            || d3d12_device_get_vkd3d_queue(list->device, list->allocator->type) != list->device->direct_queue)
        return 0;
    return offsetof(struct vkd3d_volatile_clear_arguments, copies)
            + count * (sizeof(VkCopyMemoryIndirectCommandKHR) + sizeof(uint32_t));
}

static VkDeviceAddress vkd3d_volatile_clear_scratch(struct d3d12_command_list *list,
        const struct vkd3d_volatile_buffer_clear *clear, struct d3d12_resource **scratch)
{
    unsigned int size = vkd3d_volatile_buffer_clear_scratch_size(
            (ID3D12GraphicsCommandList *)&list->ID3D12GraphicsCommandList6_iface, clear->count);
    VkDeviceAddress address;

    *scratch = unsafe_impl_from_ID3D12Resource(clear->scratch);
    if (!size || !clear->fallback_groups || (clear->scratch_offset & 7)
            || !(address = vkd3d_get_bound_buffer_address(list->device, *scratch))
            || (*scratch)->buffer_offset || (*scratch)->heap->desc.Properties.Type != D3D12_HEAP_TYPE_UPLOAD
            || !(*scratch)->heap->map_ptr
            || !(list->device->memory_properties.memoryTypes[(*scratch)->heap->vk_memory_type].propertyFlags
                    & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
            || clear->scratch_offset > (*scratch)->desc.Width || size > (*scratch)->desc.Width - clear->scratch_offset)
        return 0;
    return address + clear->scratch_offset;
}

static bool vkd3d_volatile_clear_retain_resources(struct d3d12_command_allocator *allocator,
        ID3D12Resource *scratch, ID3D12Resource *target)
{
    if (!vkd3d_array_reserve((void **)&allocator->indirect_copy_resources, &allocator->indirect_copy_resources_size,
            allocator->indirect_copy_resource_count + 1 + !!target, sizeof(*allocator->indirect_copy_resources)))
        return false;
    vkd3d_resource_incref(scratch);
    allocator->indirect_copy_resources[allocator->indirect_copy_resource_count++] = scratch;
    if (target)
    {
        vkd3d_resource_incref(target);
        allocator->indirect_copy_resources[allocator->indirect_copy_resource_count++] = target;
    }
    return true;
}

static void vkd3d_volatile_clear_dependency(struct d3d12_command_list *list)
{
    const VkMemoryBarrier memory = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;

    /* TRANSFER alone does not include the KHR indirect-copy stage in legacy synchronization. */
    VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &memory, 0, NULL, 0, NULL));
}

HRESULT vkd3d_record_deferred_buffer_copy(ID3D12GraphicsCommandList *iface, ID3D12Resource *upload,
        uint64_t offset, unsigned int capacity, ID3D12Resource *dst, uint64_t *dst_address)
{
    struct d3d12_resource *source, *target;
    struct d3d12_command_list *list;
    VkCopyMemoryIndirectCommandKHR args;
    VkDeviceAddress address, dest;
    uint8_t *map;

    STATIC_ASSERT(sizeof(struct vkd3d_deferred_copy_args) == sizeof(args));
    if (!dst_address || !upload || !dst || (offset & 7) || !capacity || (capacity & 3))
        return E_INVALIDARG;
    if (!(list = vkd3d_get_indirect_copy_list(iface))) return DXGI_ERROR_UNSUPPORTED;
    source = unsafe_impl_from_ID3D12Resource(upload);
    target = unsafe_impl_from_ID3D12Resource(dst);
    if (!(address = vkd3d_get_bound_buffer_address(list->device, source))
            || !(dest = vkd3d_get_bound_buffer_address(list->device, target))
            || source->heap->vk_memory == target->heap->vk_memory || source->buffer_offset
            || source->heap->desc.Properties.Type != D3D12_HEAP_TYPE_UPLOAD || !source->heap->map_ptr
            || !(list->device->memory_properties.memoryTypes[source->heap->vk_memory_type].propertyFlags
                    & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
            || offset > source->desc.Width
            || (uint64_t)capacity + VKD3D_DEFERRED_COPY_HEADER_SIZE > source->desc.Width - offset)
        return E_INVALIDARG;
    if (!vkd3d_volatile_clear_retain_resources(list->allocator, upload, dst)) return E_OUTOFMEMORY;
    map = (uint8_t *)source->heap->map_ptr + source->heap_offset + offset;
    address += offset;
    args = (VkCopyMemoryIndirectCommandKHR){address + VKD3D_DEFERRED_COPY_HEADER_SIZE, address + 32, 4};
    memcpy(map, &args, sizeof(args));
    memset(map + VKD3D_DEFERRED_COPY_HEADER_SIZE, 0, 4);
    d3d12_command_list_end_current_render_pass(list);
    d3d12_command_list_track_resource_usage(list, source);
    d3d12_command_list_track_resource_usage(list, target);
    vkd3d_volatile_clear_dependency(list);
    vkd3d_record_indirect_buffer_copy(list, address, 1);
    vkd3d_volatile_clear_dependency(list);
    *dst_address = dest;
    return S_OK;
}

HRESULT vkd3d_record_volatile_buffer_clear(ID3D12GraphicsCommandList *iface,
        const struct vkd3d_volatile_buffer_clear *clear)
{
    const unsigned int copy_offset = offsetof(struct vkd3d_volatile_clear_arguments, copies);
    struct vkd3d_volatile_clear_arguments args = {0};
    const struct vkd3d_vk_device_procs *vk_procs;
    VkDeviceAddress address, zero, discard;
    struct d3d12_resource *scratch;
    struct d3d12_command_list *list;
    unsigned int bytes, i;

    if (!clear || !vkd3d_volatile_buffer_clear_scratch_size(iface, clear->count))
        return DXGI_ERROR_UNSUPPORTED;
    list = unsafe_impl_from_ID3D12CommandList((ID3D12CommandList *)iface);
    if (list->is_predicated || !(list->vk_queue_flags & VK_QUEUE_COMPUTE_BIT)
            || !(address = vkd3d_volatile_clear_scratch(list, clear, &scratch))
            || !(zero = list->device->null_resources.clear_source_address))
        return E_INVALIDARG;
    if (!vkd3d_volatile_clear_retain_resources(list->allocator, clear->scratch, NULL))
        return E_OUTOFMEMORY;
    if (!d3d12_command_list_update_compute_state(list))
        return E_FAIL;

    bytes = copy_offset + clear->count * sizeof(args.copies[0]);
    discard = address + bytes;
    args.dispatch = (VkDispatchIndirectCommand){clear->fallback_groups, 1, 1};
    for (i = 0; i < clear->count; ++i)
        args.copies[i] = (VkCopyMemoryIndirectCommandKHR){zero, discard + i * sizeof(uint32_t), sizeof(uint32_t)};
    memcpy((uint8_t *)scratch->heap->map_ptr + scratch->heap_offset + clear->scratch_offset, &args, bytes);
    d3d12_command_list_track_resource_usage(list, scratch);
    vk_procs = &list->device->vk_procs;
    vkd3d_volatile_clear_dependency(list);
    vkd3d_record_indirect_buffer_copy(list, address + copy_offset, clear->count);
    VK_WORK(vkCmdDispatchIndirect, NULL, clear->scratch_offset, 1, 0, scratch->u.vk_buffer, clear->scratch_offset);
    vkd3d_volatile_clear_dependency(list);
    /* Each execution restores the fallback for a subsequent submit that
     * cannot resolve the current descriptor or record a preparation list. */
    VK_CALL(vkCmdUpdateBuffer(list->vk_command_buffer, scratch->u.vk_buffer, clear->scratch_offset, bytes, &args));
    if (vkd3d_xfer_diag_on()) { __atomic_add_fetch(&vkd3d_xfer_diag.upd_n, 1, __ATOMIC_RELAXED); __atomic_add_fetch(&vkd3d_xfer_diag.upd_b, bytes, __ATOMIC_RELAXED); }
    return S_OK;
}

HRESULT vkd3d_prepare_volatile_buffer_clear(ID3D12GraphicsCommandList *iface,
        const struct vkd3d_volatile_buffer_clear *clear, ID3D12DescriptorHeap *heap_iface, unsigned int index,
        ID3D12Resource *target, const struct vkd3d_buffer_clear_span *spans)
{
    const unsigned int copy_offset = offsetof(struct vkd3d_volatile_clear_arguments, copies);
    struct vkd3d_volatile_clear_arguments args = {.dispatch = {0, 1, 1}};
    const struct vkd3d_vk_device_procs *vk_procs;
    struct d3d12_descriptor_heap *heap;
    struct d3d12_resource *scratch, *resource;
    struct d3d12_command_list *list;
    VkDeviceAddress base, zero;
    struct d3d12_device *device;
    struct vkd3d_view *view;
    VkDeviceSize previous = 0;
    unsigned int i;

    if (!clear || !heap_iface || !spans || !vkd3d_volatile_buffer_clear_scratch_size(iface, clear->count))
        return E_INVALIDARG;
    list = unsafe_impl_from_ID3D12CommandList((ID3D12CommandList *)iface);
    device = list->device;
    heap = unsafe_impl_from_ID3D12DescriptorHeap(heap_iface);
    resource = unsafe_impl_from_ID3D12Resource(target);
    if (!heap || heap->device != device || heap->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
            || index >= heap->desc.NumDescriptors || !vkd3d_volatile_clear_scratch(list, clear, &scratch)
            || !(base = vkd3d_get_bound_buffer_address(device, resource))
            || resource->heap->vk_memory == scratch->heap->vk_memory
            || !(zero = device->null_resources.clear_source_address))
        return E_INVALIDARG;
    if (!(view = d3d12_desc_get_object_ref(((const struct d3d12_desc *)heap->descriptors) + index, device)))
        return E_INVALIDARG;
    if (view->h.magic != VKD3D_DESCRIPTOR_MAGIC_UAV
            || view->h.vk_descriptor_type != VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER
            || view->v.type != VKD3D_VIEW_TYPE_BUFFER || !view->v.u.vk_buffer_view || view->v.counter_view
            || view->v.format->vk_format != VK_FORMAT_R16G16B16A16_UINT
            || view->v.info.buffer.vk_buffer != resource->u.vk_buffer
            || view->v.info.buffer.serial != resource->view_serial)
        goto failed;
    base += view->v.info.buffer.offset - resource->buffer_offset;
    for (i = 0; i < clear->count; ++i)
    {
        const struct vkd3d_buffer_clear_span *span = &spans[i];

        if (!span->size || span->size > VKD3D_VOLATILE_CLEAR_MAX_SPAN || ((span->offset | span->size) & 7)
                || span->offset < previous || span->offset > view->v.info.buffer.size
                || span->size > view->v.info.buffer.size - span->offset)
            goto failed;
        args.copies[i] = (VkCopyMemoryIndirectCommandKHR){zero, base + span->offset, span->size};
        previous = (VkDeviceSize)span->offset + span->size;
    }
    vkd3d_view_decref(view, device);
    if (!vkd3d_volatile_clear_retain_resources(list->allocator, clear->scratch, target))
        return E_OUTOFMEMORY;
    vk_procs = &device->vk_procs;
    d3d12_command_list_end_current_render_pass(list);
    d3d12_command_list_track_resource_usage(list, scratch);
    /* A preceding execution of the recorded list may have restored this
     * range. Order the new records after that write on the same queue. */
    vkd3d_volatile_clear_dependency(list);
    VK_CALL(vkCmdUpdateBuffer(list->vk_command_buffer, scratch->u.vk_buffer, clear->scratch_offset,
            copy_offset + clear->count * sizeof(args.copies[0]), &args));
    return S_OK;

failed:
    vkd3d_view_decref(view, device);
    return E_INVALIDARG;
}

HRESULT vkd3d_indirect_zero_buffer_ranges(ID3D12GraphicsCommandList *iface, unsigned int count,
        const struct vkd3d_buffer_zero_range *ranges, ID3D12Resource *scratch,
        uint64_t scratch_offset, unsigned int zero_size)
{
    const VkMemoryBarrier after = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    const struct vkd3d_vk_device_procs *vk_procs;
    VkCopyMemoryIndirectCommandKHR records[VKD3D_INDIRECT_ZERO_MAX_RANGES];
    struct d3d12_resource *resources[VKD3D_INDIRECT_ZERO_MAX_RANGES];
    uint64_t heap_offsets[VKD3D_INDIRECT_ZERO_MAX_RANGES];
    VkDeviceAddress scratch_address, zero_address, addr;
    struct d3d12_command_allocator *allocator;
    struct d3d12_resource *source, *resource;
    struct d3d12_command_list *list;
    unsigned int arguments_size, i, j;
    struct d3d12_device *device;
    uint8_t *map;

    if (!(arguments_size = vkd3d_indirect_zero_buffer_arguments_size(iface, count)))
        return DXGI_ERROR_UNSUPPORTED;
    if (!ranges || !scratch || !zero_size || (scratch_offset & 7) || (zero_size & 3))
        return E_INVALIDARG;
    list = unsafe_impl_from_ID3D12CommandList((ID3D12CommandList *)iface);
    device = list->device;
    source = unsafe_impl_from_ID3D12Resource(scratch);
    if (!(scratch_address = vkd3d_get_bound_buffer_address(device, source))
            || (scratch_address & 3) || source->buffer_offset
            || source->heap->desc.Properties.Type != D3D12_HEAP_TYPE_UPLOAD || !source->heap->map_ptr
            || !(device->memory_properties.memoryTypes[source->heap->vk_memory_type].propertyFlags
                    & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
            || scratch_offset > source->desc.Width
            || (uint64_t)arguments_size + zero_size > source->desc.Width - scratch_offset)
        return E_INVALIDARG;
    scratch_address += scratch_offset;
    zero_address = scratch_address + arguments_size;
    for (i = 0; i < count; ++i)
    {
        const struct vkd3d_buffer_zero_range *range = &ranges[i];

        resource = unsafe_impl_from_ID3D12Resource(range->resource);
        if (!(addr = vkd3d_get_bound_buffer_address(device, resource))
                || resource->heap->vk_memory == source->heap->vk_memory
                || !range->size || range->size > zero_size || ((addr | range->offset | range->size) & 3)
                || range->offset > resource->desc.Width || range->size > resource->desc.Width - range->offset)
            return E_INVALIDARG;
        resources[i] = resource;
        heap_offsets[i] = resource->heap_offset + resource->buffer_offset + range->offset;
        for (j = 0; j < i; ++j)
        {
            if (resource->heap->vk_memory == resources[j]->heap->vk_memory
                    && heap_offsets[i] < heap_offsets[j] + records[j].size
                    && heap_offsets[j] < heap_offsets[i] + range->size)
                return E_INVALIDARG;
        }
        records[i] = (VkCopyMemoryIndirectCommandKHR){zero_address, addr + range->offset, range->size};
    }

    allocator = list->allocator;
    if (!vkd3d_array_reserve((void **)&allocator->indirect_copy_resources, &allocator->indirect_copy_resources_size,
            allocator->indirect_copy_resource_count + count + 1, sizeof(*allocator->indirect_copy_resources)))
        return E_OUTOFMEMORY;
    /* The graphics list may be reset while the queue still uses these addresses. */
    vkd3d_resource_incref(scratch);
    allocator->indirect_copy_resources[allocator->indirect_copy_resource_count++] = scratch;
    d3d12_command_list_end_current_render_pass(list);
    d3d12_command_list_track_resource_usage(list, source);
    for (i = 0; i < count; ++i)
    {
        vkd3d_resource_incref(ranges[i].resource);
        allocator->indirect_copy_resources[allocator->indirect_copy_resource_count++] = ranges[i].resource;
        d3d12_command_list_track_resource_usage(list, resources[i]);
    }
    map = (uint8_t *)source->heap->map_ptr + source->heap_offset + scratch_offset;
    memcpy(map, records, arguments_size);
    memset(map + arguments_size, 0, zero_size);
    vk_procs = &device->vk_procs;
    vkd3d_record_indirect_buffer_copy(list, scratch_address, count);
    /* Indirect copies use a dedicated stage in synchronization2. Include it
     * with ALL_COMMANDS in the legacy barrier before later guest uploads. */
    VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &after, 0, NULL, 0, NULL));
    TRACE("Zeroed %u buffer ranges with one indirect copy.\n", count);
    return S_OK;
}

HRESULT vkd3d_zero_buffer_ranges(ID3D12GraphicsCommandList *iface, unsigned int count,
        const struct vkd3d_buffer_zero_range *ranges, ID3D12Resource *zero_source, uint64_t source_offset)
{
    const VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    const struct vkd3d_vk_device_procs *vk_procs;
    struct d3d12_resource *resource, *source;
    struct d3d12_command_list *list;
    unsigned int i;

    if (!iface || iface->lpVtbl != (const ID3D12GraphicsCommandListVtbl *)&d3d12_command_list_vtbl)
        return E_NOINTERFACE;
    list = unsafe_impl_from_ID3D12CommandList((ID3D12CommandList *)iface);
    if (!list->is_recording || !count || !ranges) return E_INVALIDARG;
    if (!(list->vk_queue_flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)))
    {
        const struct vkd3d_instance *instance = list->device->vkd3d_instance;
        VkPhysicalDeviceProperties properties;

        instance->vk_procs.vkGetPhysicalDeviceProperties(list->device->vk_physical_device, &properties);
        if (min(instance->vk_api_version, properties.apiVersion) < VK_API_VERSION_1_1)
            return DXGI_ERROR_UNSUPPORTED;
    }

    source = unsafe_impl_from_ID3D12Resource(zero_source);
    if (source && (!d3d12_resource_is_buffer(source) || source->device != list->device
            || source_offset > source->desc.Width || source->desc.Width - source_offset < 4)) return E_INVALIDARG;
    for (i = 0; i < count; ++i)
    {
        const struct vkd3d_buffer_zero_range *range = &ranges[i];

        resource = unsafe_impl_from_ID3D12Resource(range->resource);
        if (!resource || resource->device != list->device || !d3d12_resource_is_buffer(resource)
                || !range->size || range->offset > resource->desc.Width || range->size > resource->desc.Width - range->offset
                || ((resource->buffer_offset | range->offset) & 3)
                || ((range->size & 3) && (!source || resource->heap == source->heap)))
            return E_INVALIDARG;
    }

    d3d12_command_list_end_current_render_pass(list);
    vk_procs = &list->device->vk_procs;
    if (source) d3d12_command_list_track_resource_usage(list, source);
    for (i = 0; i < count; ++i)
    {
        const struct vkd3d_buffer_zero_range *range = &ranges[i];
        const VkDeviceSize tail = range->size & 3, size = range->size - tail;
        VkDeviceSize offset;

        resource = unsafe_impl_from_ID3D12Resource(range->resource);
        offset = resource->buffer_offset + range->offset;
        d3d12_command_list_track_resource_usage(list, resource);
        if (size)
        {
            VK_WORK(vkCmdFillBuffer, NULL, offset, size, 0, resource->u.vk_buffer, offset, size, 0);
            if (vkd3d_xfer_diag_on()) { __atomic_add_fetch(&vkd3d_xfer_diag.fill_n, 1, __ATOMIC_RELAXED); __atomic_add_fetch(&vkd3d_xfer_diag.fill_b, size, __ATOMIC_RELAXED); }
        }
        if (tail)
        {
            const VkBufferCopy copy = {source->buffer_offset + source_offset, offset + size, tail};

            VK_WORK(vkCmdCopyBuffer, NULL, copy.srcOffset, copy.dstOffset, copy.size,
                    source->u.vk_buffer, resource->u.vk_buffer, 1, &copy);
        }
    }
    /* A guest upload can overwrite part of the zeroed range immediately. */
    VK_CALL(vkCmdPipelineBarrier(list->vk_command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, NULL, 0, NULL));
    return S_OK;
}

static HRESULT d3d12_command_list_init(struct d3d12_command_list *list,
        struct d3d12_device *device, D3D12_COMMAND_LIST_TYPE type)
{
    HRESULT hr;

    list->ID3D12GraphicsCommandList6_iface.lpVtbl = &d3d12_command_list_vtbl;
    list->ID3D12GraphicsCommandListExt1_iface.lpVtbl = &d3d12_command_list_ext_vtbl;
    list->refcount = 1;

    list->type = type;

    vkd3d_resource_list_init(&list->rtv_resources_since_last_barrier);
    vkd3d_resource_list_init(&list->dsv_resources_since_last_barrier);

    if (FAILED(hr = vkd3d_private_store_init(&list->private_store)))
        return hr;

    d3d12_device_add_ref(list->device = device);

    return hr;
}

HRESULT d3d12_command_list_create(struct d3d12_device *device, UINT node_mask,
        D3D12_COMMAND_LIST_TYPE type, struct d3d12_command_list **list)
{
    struct d3d12_command_list *object;
    size_t size = device->checkpoint_ops ? sizeof(struct vkd3d_checkpoint_list) : sizeof(*object);
    HRESULT hr;

    debug_ignored_node_mask(node_mask);

    if (!(object = vkd3d_calloc(1, size)))
        return E_OUTOFMEMORY;

    if (FAILED(hr = d3d12_command_list_init(object, device, type)))
    {
        vkd3d_free(object);
        return hr;
    }

    TRACE("Created command list %p.\n", object);

    *list = object;

    return S_OK;
}

HRESULT d3d12_command_list_reset(struct d3d12_command_list *list, ID3D12CommandAllocator *allocator_iface,
        ID3D12PipelineState *initial_pipeline_state)
{
    struct d3d12_command_allocator *allocator;
    HRESULT hr;

    if (!(allocator = unsafe_impl_from_ID3D12CommandAllocator(allocator_iface)))
    {
        WARN("Command allocator is NULL.\n");
        return E_INVALIDARG;
    }

    if (allocator->type != list->type)
    {
        WARN("Command list types do not match (allocator %#x, list %#x).\n",
                allocator->type, list->type);
        return E_INVALIDARG;
    }

    if (list->is_recording)
    {
        WARN("Command list is in the recording state.\n");
        return E_FAIL;
    }

    if (SUCCEEDED(hr = d3d12_command_allocator_allocate_command_buffer(allocator, list)))
        d3d12_command_list_reset_state(list, initial_pipeline_state);

    return hr;
}

/* ID3D12CommandQueue */
static inline struct d3d12_command_queue *impl_from_ID3D12CommandQueue(ID3D12CommandQueue *iface)
{
    return CONTAINING_RECORD(iface, struct d3d12_command_queue, ID3D12CommandQueue_iface);
}

static const GUID iid_latency_queue = {0x40ed3f96,0xe773,0xe9bc,{0xfc,0x0c,0xe9,0x55,0x60,0xc9,0x9a,0xd6}};

struct vkd3d_latency_queue_vtbl
{
    HRESULT (STDMETHODCALLTYPE *query)(IUnknown *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *addref)(IUnknown *);
    ULONG (STDMETHODCALLTYPE *release)(IUnknown *);
    HRESULT (STDMETHODCALLTYPE *notify)(IUnknown *, UINT);
};

static struct d3d12_command_queue *latency_queue(IUnknown *iface)
{
    return CONTAINING_RECORD(iface, struct d3d12_command_queue, latency_vtbl);
}

static HRESULT STDMETHODCALLTYPE latency_queue_query(IUnknown *iface, REFIID iid, void **out)
{
    return ID3D12CommandQueue_QueryInterface(&latency_queue(iface)->ID3D12CommandQueue_iface, iid, out);
}

static ULONG STDMETHODCALLTYPE latency_queue_addref(IUnknown *iface)
{
    return ID3D12CommandQueue_AddRef(&latency_queue(iface)->ID3D12CommandQueue_iface);
}

static ULONG STDMETHODCALLTYPE latency_queue_release(IUnknown *iface)
{
    return ID3D12CommandQueue_Release(&latency_queue(iface)->ID3D12CommandQueue_iface);
}

static HRESULT STDMETHODCALLTYPE latency_queue_notify(IUnknown *iface, UINT type)
{
    struct d3d12_command_queue *queue = latency_queue(iface);
    struct vkd3d_queue *target;
    HRESULT hr = S_OK;

    if (type >= ARRAY_SIZE(queue->device->latency_queues)) return E_INVALIDARG;
    target = queue->device->latency_queues[type];
    if (type == VK_OUT_OF_BAND_QUEUE_TYPE_RENDER_NV && queue->desc.Type == D3D12_COMMAND_LIST_TYPE_COMPUTE
            && queue->device->compute_queue != queue->device->direct_queue)
        target = queue->device->latency_compute_queue;
    if (!target)
    {
        WARN("No spare hardware queue for low latency type %u.\n", type);
        return E_NOTIMPL;
    }

    vkd3d_mutex_lock(&queue->op_mutex);
    if (queue->vkd3d_queue != target)
    {
        /* The fence worker and its pending sequence numbers must never
         * change physical queues once work has been submitted. */
        if (queue->submitted || queue->op_queue.count || queue->is_flushing
                || target->vk_family_index != queue->vkd3d_queue->vk_family_index)
        {
            WARN("Cannot reassign live or incompatible queue %p to type %u.\n", queue, type);
            hr = E_NOTIMPL;
        }
        else
            queue->vkd3d_queue = target;
    }
    vkd3d_mutex_unlock(&queue->op_mutex);
    return hr;
}

static const struct vkd3d_latency_queue_vtbl latency_queue_vtbl =
{
    latency_queue_query, latency_queue_addref, latency_queue_release, latency_queue_notify,
};

static HRESULT STDMETHODCALLTYPE d3d12_command_queue_QueryInterface(ID3D12CommandQueue *iface,
        REFIID riid, void **object)
{
    TRACE("iface %p, riid %s, object %p.\n", iface, debugstr_guid(riid), object);

    if (IsEqualGUID(riid, &IID_ID3D12CommandQueue)
            || IsEqualGUID(riid, &IID_ID3D12Pageable)
            || IsEqualGUID(riid, &IID_ID3D12DeviceChild)
            || IsEqualGUID(riid, &IID_ID3D12Object)
            || IsEqualGUID(riid, &IID_IUnknown))
    {
        ID3D12CommandQueue_AddRef(iface);
        *object = iface;
        return S_OK;
    }

    if (IsEqualGUID(riid, &iid_latency_queue) && impl_from_ID3D12CommandQueue(iface)->device->latency.semaphore)
    {
        ID3D12CommandQueue_AddRef(iface);
        *object = &impl_from_ID3D12CommandQueue(iface)->latency_vtbl;
        return S_OK;
    }

    WARN("%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid(riid));

    *object = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE d3d12_command_queue_AddRef(ID3D12CommandQueue *iface)
{
    struct d3d12_command_queue *command_queue = impl_from_ID3D12CommandQueue(iface);
    unsigned int refcount = vkd3d_atomic_increment_u32(&command_queue->refcount);

    TRACE("%p increasing refcount to %u.\n", command_queue, refcount);

    return refcount;
}

/* Logical queues sharing a VkQueue can pass an execute blocked on a
 * fence. Keep the pending executes in registration order, including
 * time spent publishing descriptors before the op reaches its queue.
 * The node shares the command buffer allocation and stays at a stable
 * address when the op arrays grow or swap. */
struct vkd3d_pending_execute
{
    struct list entry;
    uint64_t sequence;
    VkCommandBuffer buffers[];
};

static void vkd3d_queue_register_execute(struct vkd3d_queue *queue, struct vkd3d_pending_execute *pending)
{
    if (!queue || !queue->retire_timeline)
        return;

    vkd3d_mutex_lock(&queue->retire_mutex);
    pending->sequence = __atomic_add_fetch(&queue->retire_enqueued_execs, 1, __ATOMIC_RELEASE);
    list_add_tail(&queue->retire_pending, &pending->entry);
    vkd3d_mutex_unlock(&queue->retire_mutex);
}

static void vkd3d_queue_release_execute(struct vkd3d_queue *queue, VkCommandBuffer *buffers)
{
    struct vkd3d_pending_execute *pending = CONTAINING_RECORD(buffers, struct vkd3d_pending_execute, buffers);
    struct list *first;
    uint64_t submitted;

    if (queue && queue->retire_timeline)
    {
        vkd3d_mutex_lock(&queue->retire_mutex);
        first = list_head(&queue->retire_pending);
        list_remove(&pending->entry);
        if (first == &pending->entry)
        {
            /* Publish only the contiguous prefix. The release also covers
             * timeline updates by earlier finishers through retire_mutex. */
            if ((first = list_head(&queue->retire_pending)))
                submitted = LIST_ENTRY(first, struct vkd3d_pending_execute, entry)->sequence - 1;
            else
                submitted = __atomic_load_n(&queue->retire_enqueued_execs, __ATOMIC_RELAXED);
            __atomic_store_n(&queue->retire_submitted_execs, submitted, __ATOMIC_RELEASE);
        }
        vkd3d_mutex_unlock(&queue->retire_mutex);
    }
    vkd3d_free(pending);
}

static void d3d12_command_queue_destroy_op(struct vkd3d_cs_op_data *op)
{
    switch (op->opcode)
    {
        case VKD3D_CS_OP_WAIT:
        case VKD3D_CS_OP_WAIT_ON_CPU:
            d3d12_fence_decref(op->u.wait.fence);
            break;

        case VKD3D_CS_OP_SIGNAL:
        case VKD3D_CS_OP_SIGNAL_ON_CPU:
            d3d12_fence_decref(op->u.signal.fence);
            break;

        case VKD3D_CS_OP_EXECUTE:
            vkd3d_queue_release_execute(op->u.execute.target_vq, op->u.execute.buffers);
            break;

        case VKD3D_CS_OP_UPDATE_MAPPINGS:
        case VKD3D_CS_OP_COPY_MAPPINGS:
            break;

        case VKD3D_CS_OP_BIND_SPARSE_BUFFERS:
            vkd3d_free(op->u.bind_sparse_buffers.binds);
            vkd3d_free(op->u.bind_sparse_buffers.buffers);
            break;
    }
}

static void d3d12_command_queue_op_array_destroy(struct d3d12_command_queue_op_array *array)
{
    unsigned int i;

    for (i = 0; i < array->count; ++i)
        d3d12_command_queue_destroy_op(&array->ops[i]);

    vkd3d_free(array->ops);
}

static ULONG STDMETHODCALLTYPE d3d12_command_queue_Release(ID3D12CommandQueue *iface)
{
    struct d3d12_command_queue *command_queue = impl_from_ID3D12CommandQueue(iface);
    unsigned int refcount = vkd3d_atomic_decrement_u32(&command_queue->refcount);

    TRACE("%p decreasing refcount to %u.\n", command_queue, refcount);

    if (!refcount)
    {
        struct d3d12_device *device = command_queue->device;

        vkd3d_fence_worker_stop(&command_queue->fence_worker, device);

        vkd3d_mutex_destroy(&command_queue->op_mutex);
        d3d12_command_queue_op_array_destroy(&command_queue->op_queue);
        d3d12_command_queue_op_array_destroy(&command_queue->aux_op_queue);
        if (d3d12_device_has_pending_retirements(device) && command_queue->vkd3d_queue)
        {
            const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
            VkQueue vk_queue = vkd3d_queue_acquire(command_queue->vkd3d_queue);

            if (d3d12_device_removed_reason(device) == S_OK)
                VK_CALL(vkQueueWaitIdle(vk_queue));
            vkd3d_queue_release(command_queue->vkd3d_queue);
            d3d12_device_drain_retired_views(device, false);
        }

        vkd3d_private_store_destroy(&command_queue->private_store);

        vkd3d_free(command_queue);

        d3d12_device_release(device);
    }

    return refcount;
}

static HRESULT STDMETHODCALLTYPE d3d12_command_queue_GetPrivateData(ID3D12CommandQueue *iface,
        REFGUID guid, UINT *data_size, void *data)
{
    struct d3d12_command_queue *command_queue = impl_from_ID3D12CommandQueue(iface);

    TRACE("iface %p, guid %s, data_size %p, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return vkd3d_get_private_data(&command_queue->private_store, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_command_queue_SetPrivateData(ID3D12CommandQueue *iface,
        REFGUID guid, UINT data_size, const void *data)
{
    struct d3d12_command_queue *command_queue = impl_from_ID3D12CommandQueue(iface);

    TRACE("iface %p, guid %s, data_size %u, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return vkd3d_set_private_data(&command_queue->private_store, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_command_queue_SetPrivateDataInterface(ID3D12CommandQueue *iface,
        REFGUID guid, const IUnknown *data)
{
    struct d3d12_command_queue *command_queue = impl_from_ID3D12CommandQueue(iface);

    TRACE("iface %p, guid %s, data %p.\n", iface, debugstr_guid(guid), data);

    return vkd3d_set_private_data_interface(&command_queue->private_store, guid, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_command_queue_SetName(ID3D12CommandQueue *iface, const WCHAR *name)
{
    struct d3d12_command_queue *command_queue = impl_from_ID3D12CommandQueue(iface);
    VkQueue vk_queue;
    HRESULT hr;

    TRACE("iface %p, name %s.\n", iface, debugstr_w(name, command_queue->device->wchar_size));

    if (!(vk_queue = vkd3d_queue_acquire(command_queue->vkd3d_queue)))
    {
        ERR("Failed to acquire queue %p.\n", command_queue->vkd3d_queue);
        return E_FAIL;
    }

    hr = vkd3d_set_vk_object_name(command_queue->device, (uint64_t)(uintptr_t)vk_queue,
            VK_DEBUG_REPORT_OBJECT_TYPE_QUEUE_EXT, name);
    vkd3d_queue_release(command_queue->vkd3d_queue);
    return hr;
}

static HRESULT STDMETHODCALLTYPE d3d12_command_queue_GetDevice(ID3D12CommandQueue *iface, REFIID iid, void **device)
{
    struct d3d12_command_queue *command_queue = impl_from_ID3D12CommandQueue(iface);

    TRACE("iface %p, iid %s, device %p.\n", iface, debugstr_guid(iid), device);

    return d3d12_device_query_interface(command_queue->device, iid, device);
}

static struct vkd3d_cs_op_data *d3d12_command_queue_op_array_require_space(struct d3d12_command_queue_op_array *array)
{
    if (!vkd3d_array_reserve((void **)&array->ops, &array->size, array->count + 1, sizeof(*array->ops)))
        return NULL;

    return &array->ops[array->count++];
}

static bool clone_array_parameter(void **dst, const void *src, size_t elem_size, unsigned int count)
{
    void *buffer;

    *dst = NULL;
    if (src)
    {
        if (!(buffer = vkd3d_calloc(count, elem_size)))
            return false;
        memcpy(buffer, src, count * elem_size);
        *dst = buffer;
    }
    return true;
}

static void update_mappings_cleanup(struct vkd3d_cs_update_mappings *update_mappings)
{
    vkd3d_free(update_mappings->region_start_coordinates);
    vkd3d_free(update_mappings->region_sizes);
    vkd3d_free(update_mappings->range_flags);
    vkd3d_free(update_mappings->heap_range_offsets);
    vkd3d_free(update_mappings->range_tile_counts);
}

static void STDMETHODCALLTYPE d3d12_command_queue_UpdateTileMappings(ID3D12CommandQueue *iface,
        ID3D12Resource *resource, UINT region_count,
        const D3D12_TILED_RESOURCE_COORDINATE *region_start_coordinates, const D3D12_TILE_REGION_SIZE *region_sizes,
        ID3D12Heap *heap, UINT range_count, const D3D12_TILE_RANGE_FLAGS *range_flags,
        const UINT *heap_range_offsets, const UINT *range_tile_counts, D3D12_TILE_MAPPING_FLAGS flags)
{
    struct d3d12_resource *resource_impl = unsafe_impl_from_ID3D12Resource(resource);
    struct d3d12_command_queue *command_queue = impl_from_ID3D12CommandQueue(iface);
    struct d3d12_heap *heap_impl = unsafe_impl_from_ID3D12Heap(heap);
    struct vkd3d_cs_update_mappings update_mappings = {0};
    struct vkd3d_cs_op_data *op;

    TRACE("iface %p, resource %p, region_count %u, region_start_coordinates %p, "
            "region_sizes %p, heap %p, range_count %u, range_flags %p, heap_range_offsets %p, "
            "range_tile_counts %p, flags %#x.\n",
            iface, resource, region_count, region_start_coordinates, region_sizes, heap, range_count,
            range_flags, heap_range_offsets, range_tile_counts, flags);

    if (!region_count || !range_count)
        return;

    if (!command_queue->supports_sparse_binding)
    {
        FIXME("Command queue %p does not support sparse binding.\n", command_queue);
        return;
    }

    if (!resource_impl->tiles.subresource_count)
    {
        WARN("Resource %p is not a tiled resource.\n", resource_impl);
        return;
    }

    if (region_count > 1 && !region_start_coordinates)
    {
        WARN("Region start coordinates must not be NULL when region count is > 1.\n");
        return;
    }

    if (range_count > 1 && !range_tile_counts)
    {
        WARN("Range tile counts must not be NULL when range count is > 1.\n");
        return;
    }

    update_mappings.resource = resource_impl;
    update_mappings.heap = heap_impl;
    if (!clone_array_parameter((void **)&update_mappings.region_start_coordinates,
            region_start_coordinates, sizeof(*region_start_coordinates), region_count))
    {
        ERR("Failed to allocate region start coordinates.\n");
        return;
    }
    if (!clone_array_parameter((void **)&update_mappings.region_sizes,
            region_sizes, sizeof(*region_sizes), region_count))
    {
        ERR("Failed to allocate region sizes.\n");
        goto free_clones;
    }
    if (!clone_array_parameter((void **)&update_mappings.range_flags,
            range_flags, sizeof(*range_flags), range_count))
    {
        ERR("Failed to allocate range flags.\n");
        goto free_clones;
    }
    if (!clone_array_parameter((void **)&update_mappings.heap_range_offsets,
            heap_range_offsets, sizeof(*heap_range_offsets), range_count))
    {
        ERR("Failed to allocate heap range offsets.\n");
        goto free_clones;
    }
    if (!clone_array_parameter((void **)&update_mappings.range_tile_counts,
            range_tile_counts, sizeof(*range_tile_counts), range_count))
    {
        ERR("Failed to allocate range tile counts.\n");
        goto free_clones;
    }
    update_mappings.region_count = region_count;
    update_mappings.range_count = range_count;
    update_mappings.flags = flags;

    vkd3d_mutex_lock(&command_queue->op_mutex);

    if (!(op = d3d12_command_queue_op_array_require_space(&command_queue->op_queue)))
    {
        ERR("Failed to add op.\n");
        goto unlock_mutex;
    }

    op->opcode = VKD3D_CS_OP_UPDATE_MAPPINGS;
    op->u.update_mappings = update_mappings;

    d3d12_command_queue_submit_locked(command_queue);

    vkd3d_mutex_unlock(&command_queue->op_mutex);
    return;

unlock_mutex:
    vkd3d_mutex_unlock(&command_queue->op_mutex);
free_clones:
    update_mappings_cleanup(&update_mappings);
}

static void STDMETHODCALLTYPE d3d12_command_queue_CopyTileMappings(ID3D12CommandQueue *iface,
        ID3D12Resource *dst_resource,
        const D3D12_TILED_RESOURCE_COORDINATE *dst_region_start_coordinate,
        ID3D12Resource *src_resource,
        const D3D12_TILED_RESOURCE_COORDINATE *src_region_start_coordinate,
        const D3D12_TILE_REGION_SIZE *region_size,
        D3D12_TILE_MAPPING_FLAGS flags)
{
    struct d3d12_resource *dst_resource_impl = impl_from_ID3D12Resource(dst_resource);
    struct d3d12_resource *src_resource_impl = impl_from_ID3D12Resource(src_resource);
    struct d3d12_command_queue *command_queue = impl_from_ID3D12CommandQueue(iface);
    struct vkd3d_cs_op_data *op;

    TRACE("iface %p, dst_resource %p, dst_region_start_coordinate %p, "
            "src_resource %p, src_region_start_coordinate %p, region_size %p, flags %#x.\n",
            iface, dst_resource, dst_region_start_coordinate, src_resource,
            src_region_start_coordinate, region_size, flags);

    vkd3d_mutex_lock(&command_queue->op_mutex);

    if (!(op = d3d12_command_queue_op_array_require_space(&command_queue->op_queue)))
    {
        ERR("Failed to add op.\n");
        goto unlock_mutex;
    }
    op->opcode = VKD3D_CS_OP_COPY_MAPPINGS;
    op->u.copy_mappings.dst_resource = dst_resource_impl;
    op->u.copy_mappings.src_resource = src_resource_impl;
    op->u.copy_mappings.dst_region_start_coordinate = *dst_region_start_coordinate;
    op->u.copy_mappings.src_region_start_coordinate = *src_region_start_coordinate;
    op->u.copy_mappings.region_size = *region_size;
    op->u.copy_mappings.flags = flags;

    d3d12_command_queue_submit_locked(command_queue);

unlock_mutex:
    vkd3d_mutex_unlock(&command_queue->op_mutex);
}

static DECLSPEC_NOINLINE VkResult vkd3d_queue_execute_after_sparse(struct vkd3d_queue *queue,
        const VkSubmitInfo *execute, VkTimelineSemaphoreSubmitInfo *timeline)
{
    const struct vkd3d_vk_device_procs *vk_procs = &queue->device->vk_procs;
    uint64_t after = queue->sparse_timeline_value + 1;
    VkTimelineSemaphoreSubmitInfo sparse_timeline = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
            .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &after};
    VkSubmitInfo submits[2] = {*execute, {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &sparse_timeline,
            .signalSemaphoreCount = 1, .pSignalSemaphores = &queue->sparse_timeline}};
    VkResult vr;

    /* A later batch covers both these commands and their completion signals. */
    vkd3d_queue_set_sparse_wait(queue, &submits[0], timeline);
    if ((vr = VK_CALL(vkQueueSubmit(queue->vk_queue, ARRAY_SIZE(submits), submits, VK_NULL_HANDLE))) >= 0)
    {
        queue->sparse_wait_pending = false;
        queue->sparse_execute_signaled = true;
        queue->sparse_timeline_value = after;
    }
    return vr;
}

static unsigned int d3d12_command_queue_execute(struct d3d12_command_queue *command_queue,
        const struct vkd3d_cs_execute *execute, const struct vkd3d_cs_op_data *signals,
        unsigned int wait_count, const VkSemaphore *wait_semaphores, const uint64_t *wait_values)
{
    static const VkPipelineStageFlags wait_stages[VKD3D_MAX_EXECUTE_WAITS] = {
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
    };
    const struct vkd3d_vk_device_procs *vk_procs = &command_queue->device->vk_procs;
    struct vkd3d_queue *vkd3d_queue = command_queue->vkd3d_queue;
    VkTimelineSemaphoreSubmitInfo timeline = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    VkSubmitInfo submit_desc = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO};
    VkSemaphore semaphores[VKD3D_MAX_EXECUTE_SIGNALS + 1];
    uint64_t values[VKD3D_MAX_EXECUTE_SIGNALS + 1];
    unsigned int i, count, vk_signal_count;
    uint64_t retire_seq = 0;
    bool sparse_wait;
    VkQueue vk_queue;
    VkResult vr;
    HRESULT hr;

    vk_queue = vkd3d_queue_lock(vkd3d_queue);
    vkd3d_xfer_diag_tick(execute->buffer_count, execute->buffers);
    if (vkd3d_queue->sparse_failed)
    {
        vkd3d_queue_release(vkd3d_queue);
        return execute->signal_count;
    }

    if (wait_count && vkd3d_queue->sparse_wait_pending)
    {
        if (!vkd3d_queue_submit_sparse_wait(vkd3d_queue))
        {
            vkd3d_queue_release(vkd3d_queue);
            return execute->signal_count;
        }
    }

    /* A signal in the same submission covers these commands and all earlier
     * work on this Vulkan queue. Assign the physical values under its lock. */
    for (count = 0; count < execute->signal_count; ++count)
    {
        const struct vkd3d_cs_signal *signal = &signals[count].u.signal;

        if (!(values[count] = d3d12_fence_add_pending_timeline_signal(signal->fence, signal->value, vkd3d_queue)))
            break; /* Submit the commands and let the standalone path retry the remaining signals. */
        semaphores[count] = signal->fence->timeline_semaphore;
    }
    vk_signal_count = count;
    if (execute->buffer_count && vkd3d_queue->retire_timeline && vkd3d_queue->retire_next_seq < UINT64_MAX - 1)
    {
        retire_seq = vkd3d_queue->retire_next_seq + 1;
        __atomic_store_n(&vkd3d_queue->retire_inflight_seq, retire_seq, __ATOMIC_RELEASE);
        semaphores[vk_signal_count] = vkd3d_queue->retire_timeline;
        values[vk_signal_count] = retire_seq;
        ++vk_signal_count;
    }
    submit_desc.commandBufferCount = execute->buffer_count;
    submit_desc.pCommandBuffers = execute->buffers;
    if (wait_count)
    {
        timeline.waitSemaphoreValueCount = wait_count;
        timeline.pWaitSemaphoreValues = wait_values;
        submit_desc.pNext = &timeline;
        submit_desc.waitSemaphoreCount = wait_count;
        submit_desc.pWaitSemaphores = wait_semaphores;
        submit_desc.pWaitDstStageMask = wait_stages;
    }
    if (vk_signal_count)
    {
        timeline.signalSemaphoreValueCount = vk_signal_count;
        timeline.pSignalSemaphoreValues = values;
        submit_desc.pNext = &timeline;
        submit_desc.signalSemaphoreCount = vk_signal_count;
        submit_desc.pSignalSemaphores = semaphores;
    }
    vkd3d_queue_record_checkpoints(vkd3d_queue, execute, retire_seq);
    if ((sparse_wait = vkd3d_queue->sparse_wait_pending))
    {
        vkd3d_intervals_stop(vkd3d_queue, "sparse");
        vr = vkd3d_queue_execute_after_sparse(vkd3d_queue, &submit_desc, &timeline);
    }
    else if (vkd3d_queue->intervals && !vkd3d_queue->intervals->stopped)
        vr = vkd3d_submit_interval(vkd3d_queue, &submit_desc, execute);
    else
        vr = VK_CALL(vkQueueSubmit(vk_queue, 1, &submit_desc, VK_NULL_HANDLE));
    if (vr < 0)
    {
        if (retire_seq)
            __atomic_store_n(&vkd3d_queue->retire_inflight_seq, vkd3d_queue->retire_next_seq, __ATOMIC_RELEASE);
        for (i = 0; i < count; ++i)
            d3d12_fence_discard_timeline_signal(signals[i].u.signal.fence, values[i]);
        if (sparse_wait) vkd3d_queue->sparse_failed = true;
        vkd3d_queue_release(vkd3d_queue);
        ERR("Failed to submit queue(s), vr %d.\n", vr);
        vkd3d_device_report_fault(command_queue->device, vr);
        if (execute->signal_count || sparse_wait)
            d3d12_device_mark_as_removed(command_queue->device, hresult_from_vk_result(vr),
                    "Failed to submit command lists with completion signals, vr %d.", vr);
        return execute->signal_count;
    }

    if (retire_seq)
        vkd3d_queue->retire_next_seq = retire_seq;
    if (!sparse_wait && vkd3d_queue->sparse_execute_signaled)
        vkd3d_queue->sparse_execute_signaled = false;
    vkd3d_queue_release(vkd3d_queue);
    if (count)
    {
        for (i = 0; i < count; ++i)
            d3d12_fence_update_pending_value(signals[i].u.signal.fence);
        if (FAILED(hr = d3d12_device_flush_blocked_queues(command_queue->device)))
            ERR("Failed to flush blocked queues, hr %s.\n", debugstr_hresult(hr));
        for (i = 0; i < count; ++i)
            if (FAILED(hr = vkd3d_enqueue_timeline_semaphore(&command_queue->fence_worker,
                    semaphores[i], signals[i].u.signal.fence, values[i], vkd3d_queue)))
                ERR("Failed to enqueue completion signal, hr %s.\n", debugstr_hresult(hr));
    }
    return count;
}

static void d3d12_command_queue_submit_locked(struct d3d12_command_queue *queue)
{
    bool flushed_any = false;
    HRESULT hr;

    if (queue->op_queue.count == 1 && !queue->is_flushing)
    {
        if (FAILED(hr = d3d12_command_queue_flush_ops_locked(queue, &flushed_any)))
            ERR("Failed to flush queue, hr %s.\n", debugstr_hresult(hr));
    }
}

static HRESULT d3d12_command_queue_enqueue_execute_sync(struct d3d12_command_queue *queue,
        unsigned int wait_count, const struct vkd3d_queue_fence_signal *waits,
        UINT command_list_count, ID3D12CommandList *const *command_lists,
        unsigned int signal_count, const struct vkd3d_queue_fence_signal *signals)
{
    struct vkd3d_cs_op_data ops[VKD3D_MAX_EXECUTE_WAITS + 1 + VKD3D_MAX_EXECUTE_SIGNALS];
    struct d3d12_descriptor_heap *flushed_heaps[8];
    unsigned int flushed_heap_count = 0, j;
    unsigned int upload_prefix = 0, extra_uploads = 0;
    struct vkd3d_queue *target_vq = queue->vkd3d_queue;
    struct vkd3d_pending_execute *pending;
    struct d3d12_command_list *cmd_list;
    VkCommandBuffer *buffers;
    size_t stride = sizeof(*buffers) + (queue->device->queue_checkpoints ? sizeof(struct vkd3d_checkpoint_recording) : 0);
    bool start, flushed = false;
    unsigned int i, total_ops = wait_count + 1 + signal_count;
    HRESULT hr;

    if (command_list_count > (SIZE_MAX - sizeof(*pending)) / stride
            || !(pending = vkd3d_calloc(1, sizeof(*pending) + command_list_count * stride)))
    {
        ERR("Failed to allocate command buffer array.\n");
        return E_OUTOFMEMORY;
    }

    buffers = pending->buffers;
    vkd3d_queue_register_execute(target_vq, pending);

    for (i = 0; i < command_list_count; ++i)
    {
        cmd_list = unsafe_impl_from_ID3D12CommandList(command_lists[i]);

        if (cmd_list->is_recording || !cmd_list->is_valid)
        {
            vkd3d_queue_release_execute(target_vq, buffers);
            d3d12_device_mark_as_removed(queue->device, DXGI_ERROR_INVALID_CALL,
                    "Command list %p was not closed successfully.", command_lists[i]);
            return DXGI_ERROR_INVALID_CALL;
        }
        if (cmd_list->allocator_state && cmd_list->allocator_generation
                != __atomic_load_n(&cmd_list->allocator_state->generation, __ATOMIC_ACQUIRE))
        {
            vkd3d_queue_release_execute(target_vq, buffers);
            d3d12_device_mark_as_removed(queue->device, DXGI_ERROR_INVALID_CALL,
                    "Command list %p was invalidated by its allocator.", command_lists[i]);
            return DXGI_ERROR_INVALID_CALL;
        }

        for (j = 0; j < cmd_list->descriptor_heap_count; ++j)
        {
            struct d3d12_descriptor_heap *heap = cmd_list->descriptor_heaps[j];
            unsigned int k;

            for (k = 0; k < flushed_heap_count; ++k)
                if (flushed_heaps[k] == heap) break;
            if (k < flushed_heap_count) continue;
            if (flushed_heap_count < ARRAY_SIZE(flushed_heaps))
                flushed_heaps[flushed_heap_count++] = heap;
            vkd3d_mutex_lock(&heap->vk_sets_mutex);
            d3d12_desc_flush_vk_heap_updates_locked(heap, queue->device);
            vkd3d_mutex_unlock(&heap->vk_sets_mutex);
        }

        buffers[i] = cmd_list->vk_command_buffer;
        /* Snapshot the tag before the caller can reset the list. Only a
         * contiguous prefix can be measured with one additional marker. */
        if (cmd_list->upload_pre_barrier && queue->vkd3d_queue->intervals)
        {
            if (i == upload_prefix)
                ++upload_prefix;
            else
                ++extra_uploads;
        }
        if (queue->device->queue_checkpoints)
        {
            struct vkd3d_checkpoint_recording *recordings = (struct vkd3d_checkpoint_recording *)&buffers[command_list_count];
            recordings[i] = (struct vkd3d_checkpoint_recording){cmd_list->checkpoint_id,
                    (uintptr_t)command_lists[i], cmd_list->checkpoint_operations};
        }
    }
    if (!flushed_heap_count || d3d12_device_defer_retirements(queue->device))
        d3d12_device_schedule_retirements(queue->device);

    for (i = 0; i < wait_count; ++i)
    {
        ops[i].opcode = VKD3D_CS_OP_WAIT;
        ops[i].u.wait = (struct vkd3d_cs_wait){unsafe_impl_from_ID3D12Fence(waits[i].fence), waits[i].value};
    }
    ops[wait_count].opcode = VKD3D_CS_OP_EXECUTE;
    ops[wait_count].u.execute = (struct vkd3d_cs_execute){buffers, command_list_count, signal_count,
            upload_prefix, extra_uploads, target_vq};
    for (i = 0; i < signal_count; ++i)
    {
        ops[wait_count + 1 + i].opcode = VKD3D_CS_OP_SIGNAL;
        ops[wait_count + 1 + i].u.signal = (struct vkd3d_cs_signal){unsafe_impl_from_ID3D12Fence(signals[i].fence), signals[i].value};
    }

    vkd3d_mutex_lock(&queue->op_mutex);
    start = !queue->op_queue.count && !queue->is_flushing;
    if (!d3d12_command_queue_op_array_append(&queue->op_queue, total_ops, ops))
    {
        vkd3d_mutex_unlock(&queue->op_mutex);
        vkd3d_queue_release_execute(target_vq, buffers);
        ERR("Failed to add op.\n");
        return E_OUTOFMEMORY;
    }
    for (i = 0; i < wait_count; ++i)
        d3d12_fence_incref(ops[i].u.wait.fence);
    for (i = 0; i < signal_count; ++i)
        d3d12_fence_incref(ops[wait_count + 1 + i].u.signal.fence);
    if (start && FAILED(hr = d3d12_command_queue_flush_ops_locked(queue, &flushed)))
        ERR("Failed to flush queue, hr %s.\n", debugstr_hresult(hr));
    vkd3d_mutex_unlock(&queue->op_mutex);
    return S_OK;
}

static HRESULT d3d12_command_queue_enqueue_execute(struct d3d12_command_queue *queue,
        UINT command_list_count, ID3D12CommandList *const *command_lists,
        unsigned int signal_count, const struct vkd3d_queue_fence_signal *signals)
{
    return d3d12_command_queue_enqueue_execute_sync(queue, 0, NULL, command_list_count, command_lists,
            signal_count, signals);
}

static void STDMETHODCALLTYPE d3d12_command_queue_ExecuteCommandLists(ID3D12CommandQueue *iface,
        UINT command_list_count, ID3D12CommandList *const *command_lists)
{
    TRACE("iface %p, command_list_count %u, command_lists %p.\n", iface, command_list_count, command_lists);

    if (command_list_count)
        d3d12_command_queue_enqueue_execute(impl_from_ID3D12CommandQueue(iface), command_list_count, command_lists, 0, NULL);
}

static void STDMETHODCALLTYPE d3d12_command_queue_SetMarker(ID3D12CommandQueue *iface,
        UINT metadata, const void *data, UINT size)
{
    FIXME("iface %p, metadata %#x, data %p, size %u stub!\n",
            iface, metadata, data, size);
}

static void STDMETHODCALLTYPE d3d12_command_queue_BeginEvent(ID3D12CommandQueue *iface,
        UINT metadata, const void *data, UINT size)
{
    FIXME("iface %p, metadata %#x, data %p, size %u stub!\n",
            iface, metadata, data, size);
}

static void STDMETHODCALLTYPE d3d12_command_queue_EndEvent(ID3D12CommandQueue *iface)
{
    FIXME("iface %p stub!\n", iface);
}

static HRESULT vkd3d_enqueue_timeline_semaphore(struct vkd3d_fence_worker *worker, VkSemaphore vk_semaphore,
        struct d3d12_fence *fence, uint64_t value, struct vkd3d_queue *queue)
{
    struct vkd3d_waiting_fence *waiting_fence;

    TRACE("worker %p, fence %p, value %#"PRIx64".\n", worker, fence, value);

    vkd3d_mutex_lock(&worker->mutex);

    if (!vkd3d_array_reserve((void **)&worker->fences, &worker->fences_size,
            worker->fence_count + 1, sizeof(*worker->fences)))
    {
        ERR("Failed to add GPU timeline semaphore.\n");
        vkd3d_mutex_unlock(&worker->mutex);
        return E_OUTOFMEMORY;
    }

    waiting_fence = &worker->fences[worker->fence_count++];
    waiting_fence->fence = fence;
    waiting_fence->value = value;
    waiting_fence->u.vk_semaphore = vk_semaphore;

    d3d12_fence_incref(fence);

    vkd3d_cond_signal(&worker->cond);
    vkd3d_mutex_unlock(&worker->mutex);

    return S_OK;
}

static HRESULT STDMETHODCALLTYPE d3d12_command_queue_Signal(ID3D12CommandQueue *iface,
        ID3D12Fence *fence_iface, UINT64 value)
{
    struct d3d12_command_queue *command_queue = impl_from_ID3D12CommandQueue(iface);
    struct d3d12_fence *fence = unsafe_impl_from_ID3D12Fence(fence_iface);
    struct vkd3d_cs_op_data *op;
    HRESULT hr = S_OK;

    TRACE("iface %p, fence %p, value %#"PRIx64".\n", iface, fence_iface, value);

    vkd3d_mutex_lock(&command_queue->op_mutex);

    if (!(op = d3d12_command_queue_op_array_require_space(&command_queue->op_queue)))
    {
        ERR("Failed to add op.\n");
        hr = E_OUTOFMEMORY;
        goto done;
    }
    op->opcode = VKD3D_CS_OP_SIGNAL;
    op->u.signal.fence = fence;
    op->u.signal.value = value;

    d3d12_fence_incref(fence);

    d3d12_command_queue_submit_locked(command_queue);

done:
    vkd3d_mutex_unlock(&command_queue->op_mutex);
    return hr;
}

static HRESULT d3d12_command_queue_signal(struct d3d12_command_queue *command_queue,
        struct d3d12_fence *fence, uint64_t value)
{
    VkTimelineSemaphoreSubmitInfoKHR timeline_submit_info;
    const struct vkd3d_vk_device_procs *vk_procs;
    VkSemaphore vk_semaphore = VK_NULL_HANDLE;
    VkFence vk_fence = VK_NULL_HANDLE;
    struct vkd3d_queue *vkd3d_queue;
    uint64_t sequence_number = 0;
    uint64_t timeline_value = 0;
    struct d3d12_device *device;
    VkSubmitInfo submit_info;
    VkQueue vk_queue;
    VkResult vr;
    HRESULT hr;

    device = command_queue->device;
    vk_procs = &device->vk_procs;
    vkd3d_queue = command_queue->vkd3d_queue;

    if (!device->vk_info.KHR_timeline_semaphore)
    {
        if ((vr = d3d12_fence_create_vk_fence(fence, &vk_fence)) < 0)
        {
            WARN("Failed to create Vulkan fence, vr %d.\n", vr);
            goto fail_vkresult;
        }
    }

    if (!(vk_queue = vkd3d_queue_acquire(vkd3d_queue)))
    {
        ERR("Failed to acquire queue %p.\n", vkd3d_queue);
        hr = E_FAIL;
        goto fail;
    }

    if (vkd3d_queue->sparse_failed)
    {
        vkd3d_queue_release(vkd3d_queue);
        hr = DXGI_ERROR_DEVICE_REMOVED;
        goto fail;
    }

    if (device->vk_info.KHR_timeline_semaphore)
    {
        /* Assign the physical timeline value while holding the queue, so signals submitted to one queue reach
         * the timeline in increasing order (VUID-VkSubmitInfo-pSignalSemaphores-03242). */
        if (!(timeline_value = d3d12_fence_add_pending_timeline_signal(fence, value, vkd3d_queue)))
        {
            ERR("Failed to add pending signal.\n");
            vkd3d_queue_release(vkd3d_queue);
            return E_OUTOFMEMORY;
        }

        vk_semaphore = fence->timeline_semaphore;
        VKD3D_ASSERT(vk_semaphore);
    }

    if (!device->vk_info.KHR_timeline_semaphore && (vr = vkd3d_queue_create_vk_semaphore_locked(vkd3d_queue,
            device, &vk_semaphore)) < 0)
    {
        ERR("Failed to create Vulkan semaphore, vr %d.\n", vr);
        vk_semaphore = VK_NULL_HANDLE;
    }

    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.pNext = NULL;
    submit_info.waitSemaphoreCount = 0;
    submit_info.pWaitSemaphores = NULL;
    submit_info.pWaitDstStageMask = NULL;
    submit_info.commandBufferCount = 0;
    submit_info.pCommandBuffers = NULL;
    submit_info.signalSemaphoreCount = vk_semaphore ? 1 : 0;
    submit_info.pSignalSemaphores = &vk_semaphore;

    if (device->vk_info.KHR_timeline_semaphore)
    {
        timeline_submit_info.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO_KHR;
        timeline_submit_info.pNext = NULL;
        timeline_submit_info.pSignalSemaphoreValues = &timeline_value;
        timeline_submit_info.signalSemaphoreValueCount = submit_info.signalSemaphoreCount;
        timeline_submit_info.waitSemaphoreValueCount = 0;
        timeline_submit_info.pWaitSemaphoreValues = NULL;
        submit_info.pNext = &timeline_submit_info;
    }

    vr = VK_CALL(vkQueueSubmit(vk_queue, 1, &submit_info, vk_fence));
    if (!device->vk_info.KHR_timeline_semaphore && vr >= 0)
    {
        sequence_number = ++vkd3d_queue->submitted_sequence_number;

        /* We don't expect to overrun the 64-bit counter, but we handle it gracefully anyway. */
        if (!sequence_number)
            sequence_number = vkd3d_queue_reset_sequence_number_locked(vkd3d_queue);
    }

    vkd3d_queue_release(vkd3d_queue);

    if (vr < 0)
    {
        WARN("Failed to submit signal operation, vr %d.\n", vr);
        vkd3d_device_report_fault(device, vr);
        goto fail_vkresult;
    }

    if (device->vk_info.KHR_timeline_semaphore)
    {
        if (FAILED(hr = d3d12_fence_update_pending_value(fence)))
            return hr;

        if (FAILED(hr = d3d12_device_flush_blocked_queues(device)))
            return hr;

        vk_semaphore = fence->timeline_semaphore;
        VKD3D_ASSERT(vk_semaphore);

        return vkd3d_enqueue_timeline_semaphore(&command_queue->fence_worker,
                vk_semaphore, fence, timeline_value, vkd3d_queue);
    }

    if (vk_semaphore && SUCCEEDED(hr = d3d12_fence_add_vk_semaphore(fence, vk_semaphore, vk_fence, value, vkd3d_queue)))
        vk_semaphore = VK_NULL_HANDLE;

    vr = VK_CALL(vkGetFenceStatus(device->vk_device, vk_fence));
    if (vr == VK_NOT_READY)
    {
        if (SUCCEEDED(hr = vkd3d_enqueue_gpu_fence(&command_queue->fence_worker,
                vk_fence, fence, value, vkd3d_queue, sequence_number)))
        {
            vk_fence = VK_NULL_HANDLE;
        }
    }
    else if (vr == VK_SUCCESS)
    {
        TRACE("Already signaled %p, value %#"PRIx64".\n", fence, value);
        hr = d3d12_fence_signal(fence, value, vk_fence, false);
        vk_fence = VK_NULL_HANDLE;
        vkd3d_queue_update_sequence_number(vkd3d_queue, sequence_number, device);
    }
    else
    {
        WARN("Failed to get fence status, vr %d.\n", vr);
        vkd3d_device_report_fault(device, vr);
        hr = hresult_from_vk_result(vr);
    }

    if (vk_fence || vk_semaphore)
    {
        /* In case of an unexpected failure, try to safely destroy Vulkan objects. */
        vkd3d_queue_wait_idle(vkd3d_queue, vk_procs);
        goto fail;
    }

    return hr;

fail_vkresult:
    hr = hresult_from_vk_result(vr);
fail:
    VK_CALL(vkDestroyFence(device->vk_device, vk_fence, NULL));
    if (!device->vk_info.KHR_timeline_semaphore)
        VK_CALL(vkDestroySemaphore(device->vk_device, vk_semaphore, NULL));
    return hr;
}

static HRESULT d3d12_command_queue_wait_binary_semaphore_locked(struct d3d12_command_queue *command_queue,
        struct d3d12_fence *fence, uint64_t value)
{
    static const VkPipelineStageFlags wait_stage_mask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const struct vkd3d_vk_device_procs *vk_procs;
    struct vkd3d_signaled_semaphore *semaphore;
    uint64_t completed_value = 0;
    struct vkd3d_queue *queue;
    VkSubmitInfo submit_info;
    VkQueue vk_queue;
    VkResult vr;
    HRESULT hr;

    vk_procs = &command_queue->device->vk_procs;
    queue = command_queue->vkd3d_queue;

    semaphore = d3d12_fence_acquire_vk_semaphore_locked(fence, value, &completed_value);

    vkd3d_mutex_unlock(&fence->mutex);

    if (!semaphore && completed_value >= value)
    {
        /* We don't get a Vulkan semaphore if the fence was signaled on CPU. */
        TRACE("Already signaled %p, value %#"PRIx64".\n", fence, completed_value);
        return S_OK;
    }

    if (!(vk_queue = vkd3d_queue_acquire(queue)))
    {
        ERR("Failed to acquire queue %p.\n", queue);
        hr = E_FAIL;
        goto fail;
    }

    if (!semaphore)
    {
        if (command_queue->last_waited_fence == fence && command_queue->last_waited_fence_value >= value)
        {
            WARN("Already waited on fence %p, value %#"PRIx64".\n", fence, value);
        }
        else
        {
            WARN("Failed to acquire Vulkan semaphore for fence %p, value %#"PRIx64
                    ", completed value %#"PRIx64".\n", fence, value, completed_value);
        }

        vkd3d_queue_release(queue);
        return S_OK;
    }

    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.pNext = NULL;
    submit_info.waitSemaphoreCount = 1;
    submit_info.pWaitSemaphores = &semaphore->u.binary.vk_semaphore;
    submit_info.pWaitDstStageMask = &wait_stage_mask;
    submit_info.commandBufferCount = 0;
    submit_info.pCommandBuffers = NULL;
    submit_info.signalSemaphoreCount = 0;
    submit_info.pSignalSemaphores = NULL;

    if (!vkd3d_array_reserve((void **)&queue->semaphores, &queue->semaphores_size,
            queue->semaphore_count + 1, sizeof(*queue->semaphores)))
    {
        ERR("Failed to allocate memory for semaphore.\n");
        vkd3d_queue_release(queue);
        hr = E_OUTOFMEMORY;
        goto fail;
    }

    if ((vr = VK_CALL(vkQueueSubmit(vk_queue, 1, &submit_info, VK_NULL_HANDLE))) >= 0)
    {
        queue->semaphores[queue->semaphore_count].vk_semaphore = semaphore->u.binary.vk_semaphore;
        queue->semaphores[queue->semaphore_count].sequence_number = queue->submitted_sequence_number + 1;
        ++queue->semaphore_count;

        command_queue->last_waited_fence = fence;
        command_queue->last_waited_fence_value = value;
        fence->last_waited_value = value;
    }

    vkd3d_queue_release(queue);

    if (vr < 0)
    {
        WARN("Failed to submit wait operation, vr %d.\n", vr);
        vkd3d_device_report_fault(command_queue->device, vr);
        hr = hresult_from_vk_result(vr);
        goto fail;
    }

    d3d12_fence_remove_vk_semaphore(fence, semaphore);
    return S_OK;

fail:
    d3d12_fence_release_vk_semaphore(fence, semaphore);
    return hr;
}

static HRESULT d3d12_command_queue_wait_locked(struct d3d12_command_queue *command_queue,
        struct d3d12_fence *fence, uint64_t value)
{
    static const VkPipelineStageFlags wait_stage_mask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkTimelineSemaphoreSubmitInfoKHR timeline_submit_info;
    const struct vkd3d_vk_device_procs *vk_procs;
    struct vkd3d_queue *queue;
    VkSubmitInfo submit_info;
    uint64_t wait_value;
    VkQueue vk_queue;
    VkResult vr;

    vk_procs = &command_queue->device->vk_procs;
    queue = command_queue->vkd3d_queue;

    if (!command_queue->device->vk_info.KHR_timeline_semaphore)
        return d3d12_command_queue_wait_binary_semaphore_locked(command_queue, fence, value);

    wait_value = d3d12_fence_get_timeline_wait_value_locked(fence, value);

    /* We can unlock the fence here. The queue semaphore will not be signalled to signal_value
     * until we have submitted, so the semaphore cannot be destroyed before the call to vkQueueSubmit. */
    vkd3d_mutex_unlock(&fence->mutex);

    VKD3D_ASSERT(fence->timeline_semaphore);
    timeline_submit_info.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO_KHR;
    timeline_submit_info.pNext = NULL;
    timeline_submit_info.waitSemaphoreValueCount = 1;
    timeline_submit_info.pWaitSemaphoreValues = &wait_value;
    timeline_submit_info.signalSemaphoreValueCount = 0;
    timeline_submit_info.pSignalSemaphoreValues = NULL;

    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.pNext = &timeline_submit_info;
    submit_info.waitSemaphoreCount = 1;
    submit_info.pWaitSemaphores = &fence->timeline_semaphore;
    submit_info.pWaitDstStageMask = &wait_stage_mask;
    submit_info.commandBufferCount = 0;
    submit_info.pCommandBuffers = NULL;
    submit_info.signalSemaphoreCount = 0;
    submit_info.pSignalSemaphores = NULL;

    if (!(vk_queue = vkd3d_queue_acquire(queue)))
    {
        ERR("Failed to acquire queue %p.\n", queue);
        return E_FAIL;
    }

    vr = VK_CALL(vkQueueSubmit(vk_queue, 1, &submit_info, VK_NULL_HANDLE));

    vkd3d_queue_release(queue);

    if (vr < 0)
    {
        WARN("Failed to submit wait operation, vr %d.\n", vr);
        vkd3d_device_report_fault(command_queue->device, vr);
        return hresult_from_vk_result(vr);
    }

    return S_OK;
}

static HRESULT STDMETHODCALLTYPE d3d12_command_queue_Wait(ID3D12CommandQueue *iface,
        ID3D12Fence *fence_iface, UINT64 value)
{
    struct d3d12_command_queue *command_queue = impl_from_ID3D12CommandQueue(iface);
    struct d3d12_fence *fence = unsafe_impl_from_ID3D12Fence(fence_iface);
    struct vkd3d_cs_op_data *op;
    HRESULT hr = S_OK;

    TRACE("iface %p, fence %p, value %#"PRIx64".\n", iface, fence_iface, value);

    vkd3d_mutex_lock(&command_queue->op_mutex);

    if (!(op = d3d12_command_queue_op_array_require_space(&command_queue->op_queue)))
    {
        ERR("Failed to add op.\n");
        hr = E_OUTOFMEMORY;
        goto done;
    }
    op->opcode = VKD3D_CS_OP_WAIT;
    op->u.wait.fence = fence;
    op->u.wait.value = value;

    d3d12_fence_incref(fence);

    d3d12_command_queue_submit_locked(command_queue);

done:
    vkd3d_mutex_unlock(&command_queue->op_mutex);
    return hr;
}

static HRESULT STDMETHODCALLTYPE d3d12_command_queue_GetTimestampFrequency(ID3D12CommandQueue *iface,
        UINT64 *frequency)
{
    struct d3d12_command_queue *command_queue = impl_from_ID3D12CommandQueue(iface);
    struct d3d12_device *device = command_queue->device;

    TRACE("iface %p, frequency %p.\n", iface, frequency);

    if (!command_queue->vkd3d_queue->timestamp_bits)
    {
        WARN("Timestamp queries not supported.\n");
        return E_FAIL;
    }

    *frequency = 1000000000 / device->vk_info.device_limits.timestampPeriod;

    return S_OK;
}

#define NANOSECONDS_IN_A_SECOND 1000000000

static HRESULT STDMETHODCALLTYPE d3d12_command_queue_GetClockCalibration(ID3D12CommandQueue *iface,
        UINT64 *gpu_timestamp, UINT64 *cpu_timestamp)
{
    struct d3d12_command_queue *command_queue = impl_from_ID3D12CommandQueue(iface);
    struct d3d12_device *device = command_queue->device;
    const struct vkd3d_vk_device_procs *vk_procs;
    VkCalibratedTimestampInfoEXT infos[2];
    uint64_t timestamps[2];
    uint64_t deviations[2];
    VkResult vr;

    TRACE("iface %p, gpu_timestamp %p, cpu_timestamp %p.\n",
            iface, gpu_timestamp, cpu_timestamp);

    if (!command_queue->vkd3d_queue->timestamp_bits)
    {
        WARN("Timestamp queries not supported.\n");
        return E_FAIL;
    }

    if (!gpu_timestamp || !cpu_timestamp)
        return E_INVALIDARG;

    if (!device->vk_info.EXT_calibrated_timestamps || device->vk_host_time_domain == -1)
    {
        WARN(!device->vk_info.EXT_calibrated_timestamps
                ? "VK_EXT_calibrated_timestamps was not found. Setting timestamps to zero.\n"
                : "Device and/or host time domain is not available. Setting timestamps to zero.\n");
        *gpu_timestamp = 0;
        *cpu_timestamp = 0;
        return S_OK;
    }

    vk_procs = &device->vk_procs;

    infos[0].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT;
    infos[0].pNext = NULL;
    infos[0].timeDomain = VK_TIME_DOMAIN_DEVICE_EXT;
    infos[1].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT;
    infos[1].pNext = NULL;
    infos[1].timeDomain = device->vk_host_time_domain;

    if ((vr = VK_CALL(vkGetCalibratedTimestampsEXT(command_queue->device->vk_device,
            ARRAY_SIZE(infos), infos, timestamps, deviations))) < 0)
    {
        WARN("Failed to get calibrated timestamps, vr %d.\n", vr);
        return E_FAIL;
    }

    if (infos[1].timeDomain == VK_TIME_DOMAIN_CLOCK_MONOTONIC_RAW_EXT
            || infos[1].timeDomain == VK_TIME_DOMAIN_CLOCK_MONOTONIC_EXT)
    {
        /* Convert monotonic clock to match Wine's RtlQueryPerformanceFrequency(). */
        timestamps[1] /= NANOSECONDS_IN_A_SECOND / device->vkd3d_instance->host_ticks_per_second;
    }

    *gpu_timestamp = timestamps[0];
    *cpu_timestamp = timestamps[1];

    return S_OK;
}

static D3D12_COMMAND_QUEUE_DESC * STDMETHODCALLTYPE d3d12_command_queue_GetDesc(ID3D12CommandQueue *iface,
        D3D12_COMMAND_QUEUE_DESC *desc)
{
    struct d3d12_command_queue *command_queue = impl_from_ID3D12CommandQueue(iface);

    TRACE("iface %p, desc %p.\n", iface, desc);

    *desc = command_queue->desc;
    return desc;
}

static const struct ID3D12CommandQueueVtbl d3d12_command_queue_vtbl =
{
    /* IUnknown methods */
    d3d12_command_queue_QueryInterface,
    d3d12_command_queue_AddRef,
    d3d12_command_queue_Release,
    /* ID3D12Object methods */
    d3d12_command_queue_GetPrivateData,
    d3d12_command_queue_SetPrivateData,
    d3d12_command_queue_SetPrivateDataInterface,
    d3d12_command_queue_SetName,
    /* ID3D12DeviceChild methods */
    d3d12_command_queue_GetDevice,
    /* ID3D12CommandQueue methods */
    d3d12_command_queue_UpdateTileMappings,
    d3d12_command_queue_CopyTileMappings,
    d3d12_command_queue_ExecuteCommandLists,
    d3d12_command_queue_SetMarker,
    d3d12_command_queue_BeginEvent,
    d3d12_command_queue_EndEvent,
    d3d12_command_queue_Signal,
    d3d12_command_queue_Wait,
    d3d12_command_queue_GetTimestampFrequency,
    d3d12_command_queue_GetClockCalibration,
    d3d12_command_queue_GetDesc,
};

static void d3d12_command_queue_swap_queues(struct d3d12_command_queue *queue)
{
    struct d3d12_command_queue_op_array array;

    array = queue->op_queue;
    queue->op_queue = queue->aux_op_queue;
    queue->aux_op_queue = array;
}

static bool d3d12_command_queue_op_array_append(struct d3d12_command_queue_op_array *array,
        size_t count, const struct vkd3d_cs_op_data *new_ops)
{
    if (!vkd3d_array_reserve((void **)&array->ops, &array->size, array->count + count, sizeof(*array->ops)))
    {
        ERR("Cannot reserve memory for %zu new ops.\n", count);
        return false;
    }

    memcpy(&array->ops[array->count], new_ops, count * sizeof(*array->ops));
    array->count += count;

    return true;
}

static void d3d12_command_queue_delete_aux_ops(struct d3d12_command_queue *queue,
        unsigned int done_count)
{
    queue->aux_op_queue.count -= done_count;
    memmove(queue->aux_op_queue.ops, &queue->aux_op_queue.ops[done_count],
            queue->aux_op_queue.count * sizeof(*queue->aux_op_queue.ops));
}

static HRESULT d3d12_command_queue_fixup_after_flush_locked(struct d3d12_command_queue *queue)
{
    d3d12_command_queue_swap_queues(queue);

    d3d12_command_queue_op_array_append(&queue->op_queue, queue->aux_op_queue.count, queue->aux_op_queue.ops);

    queue->aux_op_queue.count = 0;
    queue->is_flushing = false;

    return d3d12_command_queue_record_as_blocked(queue);
}

static HRESULT d3d12_command_queue_flush_ops(struct d3d12_command_queue *queue, bool *flushed_any)
{
    HRESULT hr;

    vkd3d_mutex_lock(&queue->op_mutex);

    /* This function may be re-entered when invoking
     * d3d12_command_queue_signal().  The first call is responsible
     * for re-adding the queue to the flush list. */
    if (queue->is_flushing)
    {
        vkd3d_mutex_unlock(&queue->op_mutex);
        return S_OK;
    }

    hr = d3d12_command_queue_flush_ops_locked(queue, flushed_any);

    vkd3d_mutex_unlock(&queue->op_mutex);

    return hr;
}

static void d3d12_command_queue_bind_sparse_buffers(struct d3d12_command_queue *command_queue,
        const struct vkd3d_cs_bind_sparse_buffers *op)
{
    struct d3d12_device *device = command_queue->device;
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    struct vkd3d_queue *queue = command_queue->vkd3d_queue;
    VkTimelineSemaphoreSubmitInfoKHR timeline = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO_KHR};
    VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, &timeline};
    VkBindSparseInfo bind = {VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, &timeline};
    uint64_t before, bound;
    VkQueue vk_queue;
    VkResult vr;

    vk_queue = vkd3d_queue_lock(queue);
    if (queue->sparse_failed) goto done;
    if (!queue->sparse_timeline)
    {
        VkSemaphore semaphore;

        if ((vr = vkd3d_create_timeline_semaphore(device, 0, &semaphore)) < 0) goto failed;
        queue->sparse_timeline = semaphore;
    }
    if (queue->sparse_timeline_value > UINT64_MAX - 3)
    {
        vr = VK_ERROR_UNKNOWN;
        goto failed;
    }
    before = queue->sparse_timeline_value;
    /* A preceding bind or the command batch that consumed it can already
     * cover all earlier work. Other operations need a fresh signal. */
    if (!queue->sparse_wait_pending && !queue->sparse_execute_signaled)
    {
        ++before;
        timeline.signalSemaphoreValueCount = 1;
        timeline.pSignalSemaphoreValues = &before;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &queue->sparse_timeline;
        if ((vr = VK_CALL(vkQueueSubmit(vk_queue, 1, &submit, VK_NULL_HANDLE))) < 0) goto failed;
        queue->sparse_timeline_value = before;
    }
    bound = before + 1;

    timeline.waitSemaphoreValueCount = 1;
    timeline.pWaitSemaphoreValues = &before;
    timeline.signalSemaphoreValueCount = 1;
    timeline.pSignalSemaphoreValues = &bound;
    bind.waitSemaphoreCount = bind.signalSemaphoreCount = 1;
    bind.pWaitSemaphores = bind.pSignalSemaphores = &queue->sparse_timeline;
    bind.bufferBindCount = op->count;
    bind.pBufferBinds = op->buffers;
    if ((vr = VK_CALL(vkQueueBindSparse(vk_queue, 1, &bind, VK_NULL_HANDLE))) < 0) goto failed;
    queue->sparse_timeline_value = bound;
    queue->sparse_wait_pending = true;
    queue->sparse_execute_signaled = false;
    goto done;

failed:
    queue->sparse_failed = true;
    vkd3d_device_report_fault(device, vr);
    d3d12_device_mark_as_removed(device, hresult_from_vk_result(vr), "Sparse buffer binding failed, vr %d.", vr);
done:
    vkd3d_queue_release(queue);
}

/* flushed_any is initialised by the caller. */
static HRESULT d3d12_command_queue_flush_ops_locked(struct d3d12_command_queue *queue, bool *flushed_any)
{
    struct vkd3d_cs_op_data *op;
    struct d3d12_fence *fence;
    unsigned int i;
    HRESULT hr;

    queue->submitted = true;
    queue->is_flushing = true;

    VKD3D_ASSERT(queue->aux_op_queue.count == 0);

    while (queue->op_queue.count != 0)
    {
        d3d12_command_queue_swap_queues(queue);

        vkd3d_mutex_unlock(&queue->op_mutex);

        for (i = 0; i < queue->aux_op_queue.count; ++i)
        {
            unsigned int signalled = 0;

            op = &queue->aux_op_queue.ops[i];
            switch (op->opcode)
            {
                case VKD3D_CS_OP_WAIT:
                case VKD3D_CS_OP_WAIT_ON_CPU:
                {
                    bool wait_on_cpu = op->opcode == VKD3D_CS_OP_WAIT_ON_CPU;
                    uint64_t value = op->u.wait.value;

                    fence = op->u.wait.fence;
                    vkd3d_mutex_lock(&fence->mutex);
                    if (value > (wait_on_cpu ? fence->value : fence->max_pending_value))
                    {
                        uint64_t last_waited_value = fence->last_waited_value;

                        vkd3d_mutex_unlock(&fence->mutex);
                        d3d12_command_queue_delete_aux_ops(queue, i);
                        if (!wait_on_cpu && op->u.wait.value <= last_waited_value)
                            ERR("Waiting on a value already waited on by a fence (%p %"PRIx64" <= %"PRIx64").  "
                                "This application probably requires Vulkan timeline semaphores to work correctly.\n",
                                fence, op->u.wait.value, last_waited_value);
                        vkd3d_mutex_lock(&queue->op_mutex);
                        hr = d3d12_command_queue_fixup_after_flush_locked(queue);
                        if (wait_on_cpu && SUCCEEDED(hr))
                        {
                            bool submitted;

                            /* The worker can release the handoff while this
                             * queue is being added to the blocked list. */
                            vkd3d_mutex_lock(&fence->mutex);
                            submitted = fence->value >= value;
                            vkd3d_mutex_unlock(&fence->mutex);
                            if (submitted)
                            {
                                vkd3d_mutex_unlock(&queue->op_mutex);
                                hr = d3d12_device_flush_blocked_queues(queue->device);
                                vkd3d_mutex_lock(&queue->op_mutex);
                            }
                        }
                        return hr;
                    }
                    if (wait_on_cpu)
                        vkd3d_mutex_unlock(&fence->mutex);
                    else if (queue->device->vk_info.KHR_timeline_semaphore
                            && i + 1 < queue->aux_op_queue.count
                            && queue->aux_op_queue.ops[i + 1].opcode == VKD3D_CS_OP_EXECUTE)
                    {
                        VkSemaphore wait_sem = fence->timeline_semaphore;
                        uint64_t wait_val = d3d12_fence_get_timeline_wait_value_locked(fence, value);
                        struct vkd3d_cs_op_data *exec_op = &queue->aux_op_queue.ops[i + 1];

                        vkd3d_mutex_unlock(&fence->mutex);
                        /* Combine this timeline wait with the immediately following Execute + Signals into 1 vkQueueSubmit! */
                        signalled = 1 + d3d12_command_queue_execute(queue, &exec_op->u.execute, exec_op + 1,
                                1, &wait_sem, &wait_val);
                    }
                    else
                        d3d12_command_queue_wait_locked(queue, fence, value);
                    break;
                }

                case VKD3D_CS_OP_SIGNAL:
                    d3d12_command_queue_signal(queue, op->u.signal.fence, op->u.signal.value);
                    break;

                case VKD3D_CS_OP_SIGNAL_ON_CPU:
                    if (FAILED(hr = d3d12_fence_Signal(&op->u.signal.fence->ID3D12Fence1_iface, op->u.signal.value)))
                        ERR("Failed to signal fence %p, hr %s.\n", op->u.signal.fence, debugstr_hresult(hr));
                    break;

                case VKD3D_CS_OP_EXECUTE:
                    signalled = d3d12_command_queue_execute(queue, &op->u.execute, op + 1, 0, NULL, NULL);
                    break;

                case VKD3D_CS_OP_UPDATE_MAPPINGS:
                    FIXME("Tiled resource binding is not supported yet.\n");
                    update_mappings_cleanup(&op->u.update_mappings);
                    break;

                case VKD3D_CS_OP_COPY_MAPPINGS:
                    FIXME("Tiled resource mapping copying is not supported yet.\n");
                    break;

                case VKD3D_CS_OP_BIND_SPARSE_BUFFERS:
                    d3d12_command_queue_bind_sparse_buffers(queue, &op->u.bind_sparse_buffers);
                    break;

                default:
                    vkd3d_unreachable();
            }

            d3d12_command_queue_destroy_op(op);
            while (signalled)
            {
                d3d12_command_queue_destroy_op(&queue->aux_op_queue.ops[++i]);
                --signalled;
            }

            *flushed_any |= true;
        }

        queue->aux_op_queue.count = 0;

        vkd3d_mutex_lock(&queue->op_mutex);
    }

    queue->is_flushing = false;

    return S_OK;
}

static void d3d12_command_queue_op_array_init(struct d3d12_command_queue_op_array *array)
{
    array->ops = NULL;
    array->count = 0;
    array->size = 0;
}

static HRESULT d3d12_command_queue_init(struct d3d12_command_queue *queue,
        struct d3d12_device *device, const D3D12_COMMAND_QUEUE_DESC *desc)
{
    HRESULT hr;

    queue->ID3D12CommandQueue_iface.lpVtbl = &d3d12_command_queue_vtbl;
    queue->latency_vtbl = &latency_queue_vtbl;
    queue->submitted = false;
    queue->refcount = 1;

    queue->desc = *desc;
    if (!queue->desc.NodeMask)
        queue->desc.NodeMask = 0x1;

    if (!(queue->vkd3d_queue = d3d12_device_get_vkd3d_queue(device, desc->Type)))
        return E_NOTIMPL;

    queue->last_waited_fence = NULL;
    queue->last_waited_fence_value = 0;

    d3d12_command_queue_op_array_init(&queue->op_queue);
    queue->is_flushing = false;

    d3d12_command_queue_op_array_init(&queue->aux_op_queue);

    if (desc->Priority == D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME)
    {
        FIXME("Global realtime priority is not implemented.\n");
        return E_NOTIMPL;
    }

    if (desc->Priority)
        FIXME("Ignoring priority %#x.\n", desc->Priority);
    if (desc->Flags)
        FIXME("Ignoring flags %#x.\n", desc->Flags);

    if (FAILED(hr = vkd3d_private_store_init(&queue->private_store)))
        return hr;

    vkd3d_mutex_init(&queue->op_mutex);

    if (FAILED(hr = vkd3d_fence_worker_start(&queue->fence_worker, queue, device)))
        goto fail_destroy_op_mutex;

    queue->supports_sparse_binding = !!(queue->vkd3d_queue->vk_queue_flags & VK_QUEUE_SPARSE_BINDING_BIT);

    d3d12_device_add_ref(queue->device = device);

    return S_OK;

fail_destroy_op_mutex:
    vkd3d_mutex_destroy(&queue->op_mutex);
    vkd3d_private_store_destroy(&queue->private_store);
    return hr;
}

HRESULT d3d12_command_queue_create(struct d3d12_device *device,
        const D3D12_COMMAND_QUEUE_DESC *desc, struct d3d12_command_queue **queue)
{
    struct d3d12_command_queue *object;
    HRESULT hr;

    if (!(object = vkd3d_malloc(sizeof(*object))))
        return E_OUTOFMEMORY;

    if (FAILED(hr = d3d12_command_queue_init(object, device, desc)))
    {
        vkd3d_free(object);
        return hr;
    }

    TRACE("Created command queue %p.\n", object);

    *queue = object;

    return S_OK;
}

uint32_t vkd3d_get_vk_queue_family_index(ID3D12CommandQueue *queue)
{
    struct d3d12_command_queue *d3d12_queue = impl_from_ID3D12CommandQueue(queue);

    return d3d12_queue->vkd3d_queue->vk_family_index;
}

VkQueue vkd3d_acquire_vk_queue(ID3D12CommandQueue *queue)
{
    struct d3d12_command_queue *d3d12_queue = impl_from_ID3D12CommandQueue(queue);
    VkQueue vk_queue = vkd3d_queue_acquire(d3d12_queue->vkd3d_queue);

    if (d3d12_queue->op_queue.count)
        WARN("Acquired command queue %p with %zu remaining ops.\n", d3d12_queue, d3d12_queue->op_queue.count);
    else if (d3d12_queue->is_flushing)
        WARN("Acquired command queue %p which is flushing.\n", d3d12_queue);

    return vk_queue;
}

VkQueue vkd3d_acquire_vk_queue_after_handoff(ID3D12CommandQueue *queue)
{
    /* The ready fence has fired. Pending ops are expected behind the handoff. */
    return vkd3d_queue_acquire(impl_from_ID3D12CommandQueue(queue)->vkd3d_queue);
}

void vkd3d_release_vk_queue(ID3D12CommandQueue *queue)
{
    struct d3d12_command_queue *d3d12_queue = impl_from_ID3D12CommandQueue(queue);

    return vkd3d_queue_release(d3d12_queue->vkd3d_queue);
}

HRESULT vkd3d_queue_signal_on_cpu(ID3D12CommandQueue *iface, ID3D12Fence *fence_iface, uint64_t value)
{
    struct d3d12_command_queue *command_queue = impl_from_ID3D12CommandQueue(iface);
    struct d3d12_fence *fence = unsafe_impl_from_ID3D12Fence(fence_iface);
    struct vkd3d_cs_op_data *op;
    HRESULT hr = S_OK;

    TRACE("iface %p, fence %p, value %#"PRIx64".\n", iface, fence_iface, value);

    vkd3d_mutex_lock(&command_queue->op_mutex);

    if (!(op = d3d12_command_queue_op_array_require_space(&command_queue->op_queue)))
    {
        ERR("Failed to add op.\n");
        hr = E_OUTOFMEMORY;
        goto done;
    }
    op->opcode = VKD3D_CS_OP_SIGNAL_ON_CPU;
    op->u.signal.fence = fence;
    op->u.signal.value = value;

    d3d12_fence_incref(fence);

    d3d12_command_queue_submit_locked(command_queue);

done:
    vkd3d_mutex_unlock(&command_queue->op_mutex);
    return hr;
}

HRESULT vkd3d_queue_execute_and_signal(ID3D12CommandQueue *iface, unsigned int list_count,
        ID3D12CommandList *const *lists, unsigned int signal_count, const struct vkd3d_queue_fence_signal *signals)
{
    struct d3d12_command_queue *queue;
    unsigned int i, j;

    if (!iface || iface->lpVtbl != &d3d12_command_queue_vtbl) return E_NOTIMPL;
    queue = impl_from_ID3D12CommandQueue(iface);
    if (!queue->device->vk_info.KHR_timeline_semaphore) return E_NOTIMPL;
    if (!list_count || !lists || !signal_count || signal_count > VKD3D_MAX_EXECUTE_SIGNALS || !signals)
        return E_INVALIDARG;
    for (i = 0; i < signal_count; ++i)
    {
        ID3D12Fence1 *iface1 = (ID3D12Fence1 *)signals[i].fence;

        if (!iface1 || iface1->lpVtbl != &d3d12_fence_vtbl
                || impl_from_ID3D12Fence1(iface1)->device != queue->device) return E_INVALIDARG;
        for (j = 0; j < i; ++j)
            if (signals[i].fence == signals[j].fence) return E_INVALIDARG;
    }
    return d3d12_command_queue_enqueue_execute(queue, list_count, lists, signal_count, signals);
}

HRESULT vkd3d_queue_execute_sync(ID3D12CommandQueue *iface, unsigned int wait_count,
        const struct vkd3d_queue_fence_signal *waits, unsigned int list_count,
        ID3D12CommandList *const *lists, unsigned int signal_count, const struct vkd3d_queue_fence_signal *signals)
{
    struct d3d12_command_queue *queue;
    unsigned int i, j;

    if (!iface || iface->lpVtbl != &d3d12_command_queue_vtbl) return E_NOTIMPL;
    queue = impl_from_ID3D12CommandQueue(iface);
    if (!queue->device->vk_info.KHR_timeline_semaphore) return E_NOTIMPL;
    if (!list_count || !lists || wait_count > VKD3D_MAX_EXECUTE_WAITS || (wait_count && !waits)
            || signal_count > VKD3D_MAX_EXECUTE_SIGNALS || (signal_count && !signals))
        return E_INVALIDARG;
    for (i = 0; i < wait_count; ++i)
    {
        ID3D12Fence1 *iface1 = (ID3D12Fence1 *)waits[i].fence;

        if (!iface1 || iface1->lpVtbl != &d3d12_fence_vtbl
                || impl_from_ID3D12Fence1(iface1)->device != queue->device) return E_INVALIDARG;
    }
    for (i = 0; i < signal_count; ++i)
    {
        ID3D12Fence1 *iface1 = (ID3D12Fence1 *)signals[i].fence;

        if (!iface1 || iface1->lpVtbl != &d3d12_fence_vtbl
                || impl_from_ID3D12Fence1(iface1)->device != queue->device) return E_INVALIDARG;
        for (j = 0; j < i; ++j)
            if (signals[i].fence == signals[j].fence) return E_INVALIDARG;
    }
    return d3d12_command_queue_enqueue_execute_sync(queue, wait_count, waits, list_count, lists, signal_count, signals);
}

/* Reserve a position in the D3D12 queue for a Vulkan presentation blit.
 * Later D3D12 operations stay queued until DXGI has submitted the blit. */
HRESULT vkd3d_queue_present_source(ID3D12CommandQueue *iface, ID3D12Resource *source,
        D3D12_RESOURCE_STATES state, ID3D12Fence *ready_iface, ID3D12Fence *submitted_iface,
        uint64_t value, VkImage *image, VkImageLayout *layout)
{
    struct d3d12_command_queue *queue = impl_from_ID3D12CommandQueue(iface);
    struct d3d12_resource *resource = unsafe_impl_from_ID3D12Resource(source);
    struct d3d12_fence *ready = unsafe_impl_from_ID3D12Fence(ready_iface);
    struct d3d12_fence *submitted = unsafe_impl_from_ID3D12Fence(submitted_iface);
    struct vkd3d_cs_op_data ops[] = {
        {.opcode = VKD3D_CS_OP_SIGNAL_ON_CPU, .u.signal = {ready, value}},
        {.opcode = VKD3D_CS_OP_WAIT_ON_CPU, .u.wait = {submitted, value}},
    };
    VkPipelineStageFlags stages;
    VkAccessFlags access;
    bool start, flushed = false;
    HRESULT hr;

    if (queue->desc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT || !resource || resource->device != queue->device
            || resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
            || resource->desc.SampleDesc.Count != 1 || resource->desc.DepthOrArraySize != 1
            || resource->desc.MipLevels != 1 || resource->format->vk_format != VK_FORMAT_R8G8B8A8_UNORM
            || (resource->flags & (VKD3D_RESOURCE_EXTERNAL | VKD3D_RESOURCE_PUBLIC_FLAGS
                    | VKD3D_RESOURCE_LINEAR_TILING))
            || !is_valid_resource_state(state)
            || !vk_barrier_parameters_from_d3d12_resource_state(state, 0, resource,
                    queue->vkd3d_queue->vk_queue_flags, &queue->device->vk_info, &access, &stages, layout, queue->device))
        return DXGI_ERROR_UNSUPPORTED;

    *image = resource->u.vk_image;
    vkd3d_mutex_lock(&queue->op_mutex);
    start = !queue->op_queue.count && !queue->is_flushing;
    if (!d3d12_command_queue_op_array_append(&queue->op_queue, ARRAY_SIZE(ops), ops))
    {
        vkd3d_mutex_unlock(&queue->op_mutex);
        return E_OUTOFMEMORY;
    }
    d3d12_fence_incref(ready);
    d3d12_fence_incref(submitted);
    if (start && FAILED(hr = d3d12_command_queue_flush_ops_locked(queue, &flushed)))
        ERR("Failed to flush presentation handoff, hr %s.\n", debugstr_hresult(hr));
    vkd3d_mutex_unlock(&queue->op_mutex);
    return S_OK;
}

BOOL vkd3d_queue_supports_sparse_buffers(ID3D12CommandQueue *iface)
{
    struct d3d12_command_queue *queue;

    if (!iface || iface->lpVtbl != &d3d12_command_queue_vtbl) return FALSE;
    queue = impl_from_ID3D12CommandQueue(iface);
    return queue->supports_sparse_binding && queue->device->vk_info.sparse_buffer_aliasing
            && queue->device->vk_info.KHR_timeline_semaphore && queue->device->vk_procs.vkQueueBindSparse;
}

HRESULT vkd3d_queue_bind_sparse_buffers(ID3D12CommandQueue *iface, unsigned int count,
        const VkSparseBufferMemoryBindInfo *buffers)
{
    struct vkd3d_cs_bind_sparse_buffers bind = {0};
    struct d3d12_command_queue *queue;
    struct vkd3d_cs_op_data *op;
    size_t bind_count = 0;
    unsigned int i;

    if (!iface || !count || !buffers) return E_INVALIDARG;
    if (!vkd3d_queue_supports_sparse_buffers(iface)) return DXGI_ERROR_UNSUPPORTED;
    queue = impl_from_ID3D12CommandQueue(iface);

    for (i = 0; i < count; ++i)
    {
        if (!buffers[i].buffer || !buffers[i].bindCount || !buffers[i].pBinds
                || buffers[i].bindCount > SIZE_MAX - bind_count)
            return E_INVALIDARG;
        bind_count += buffers[i].bindCount;
    }

    if (!(bind.buffers = vkd3d_calloc(count, sizeof(*bind.buffers)))) return E_OUTOFMEMORY;
    if (!(bind.binds = vkd3d_calloc(bind_count, sizeof(*bind.binds))))
    {
        vkd3d_free(bind.buffers);
        return E_OUTOFMEMORY;
    }
    bind.count = count;
    for (i = 0, bind_count = 0; i < count; ++i)
    {
        memcpy(bind.binds + bind_count, buffers[i].pBinds, buffers[i].bindCount * sizeof(*bind.binds));
        bind.buffers[i] = buffers[i];
        bind.buffers[i].pBinds = bind.binds + bind_count;
        bind_count += buffers[i].bindCount;
    }

    vkd3d_mutex_lock(&queue->op_mutex);
    if (!(op = d3d12_command_queue_op_array_require_space(&queue->op_queue)))
    {
        vkd3d_mutex_unlock(&queue->op_mutex);
        vkd3d_free(bind.binds);
        vkd3d_free(bind.buffers);
        return E_OUTOFMEMORY;
    }
    op->opcode = VKD3D_CS_OP_BIND_SPARSE_BUFFERS;
    op->u.bind_sparse_buffers = bind;
    d3d12_command_queue_submit_locked(queue);
    vkd3d_mutex_unlock(&queue->op_mutex);

    return S_OK;
}

HRESULT vkd3d_create_async_direct_queue(ID3D12Device *iface,
        const D3D12_COMMAND_QUEUE_DESC *desc, REFIID iid, void **out)
{
    struct d3d12_device *device = unsafe_impl_from_ID3D12Device9((ID3D12Device9 *)iface);
    struct d3d12_command_queue *object;
    D3D12_COMMAND_QUEUE_DESC direct_desc;
    HRESULT hr;

    if (!device || !desc || !out)
        return E_INVALIDARG;
    direct_desc = *desc;
    direct_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(hr = d3d12_command_queue_create(device, &direct_desc, &object)))
        return hr;
    if (device->async_direct_queue)
        object->vkd3d_queue = device->async_direct_queue;
    return return_interface(&object->ID3D12CommandQueue_iface, &IID_ID3D12CommandQueue, iid, out);
}

/* ID3D12CommandSignature */
static inline struct d3d12_command_signature *impl_from_ID3D12CommandSignature(ID3D12CommandSignature *iface)
{
    return CONTAINING_RECORD(iface, struct d3d12_command_signature, ID3D12CommandSignature_iface);
}

static HRESULT STDMETHODCALLTYPE d3d12_command_signature_QueryInterface(ID3D12CommandSignature *iface,
        REFIID iid, void **out)
{
    TRACE("iface %p, iid %s, out %p.\n", iface, debugstr_guid(iid), out);

    if (IsEqualGUID(iid, &IID_ID3D12CommandSignature)
            || IsEqualGUID(iid, &IID_ID3D12Pageable)
            || IsEqualGUID(iid, &IID_ID3D12DeviceChild)
            || IsEqualGUID(iid, &IID_ID3D12Object)
            || IsEqualGUID(iid, &IID_IUnknown))
    {
        ID3D12CommandSignature_AddRef(iface);
        *out = iface;
        return S_OK;
    }

    WARN("%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid(iid));

    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE d3d12_command_signature_AddRef(ID3D12CommandSignature *iface)
{
    struct d3d12_command_signature *signature = impl_from_ID3D12CommandSignature(iface);
    unsigned int refcount = vkd3d_atomic_increment_u32(&signature->refcount);

    TRACE("%p increasing refcount to %u.\n", signature, refcount);

    return refcount;
}

static ULONG STDMETHODCALLTYPE d3d12_command_signature_Release(ID3D12CommandSignature *iface)
{
    struct d3d12_command_signature *signature = impl_from_ID3D12CommandSignature(iface);
    unsigned int refcount = vkd3d_atomic_decrement_u32(&signature->refcount);

    TRACE("%p decreasing refcount to %u.\n", signature, refcount);

    if (!refcount)
        d3d12_command_signature_decref(signature);

    return refcount;
}

static HRESULT STDMETHODCALLTYPE d3d12_command_signature_GetPrivateData(ID3D12CommandSignature *iface,
        REFGUID guid, UINT *data_size, void *data)
{
    struct d3d12_command_signature *signature = impl_from_ID3D12CommandSignature(iface);

    TRACE("iface %p, guid %s, data_size %p, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return vkd3d_get_private_data(&signature->private_store, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_command_signature_SetPrivateData(ID3D12CommandSignature *iface,
        REFGUID guid, UINT data_size, const void *data)
{
    struct d3d12_command_signature *signature = impl_from_ID3D12CommandSignature(iface);

    TRACE("iface %p, guid %s, data_size %u, data %p.\n", iface, debugstr_guid(guid), data_size, data);

    return vkd3d_set_private_data(&signature->private_store, guid, data_size, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_command_signature_SetPrivateDataInterface(ID3D12CommandSignature *iface,
        REFGUID guid, const IUnknown *data)
{
    struct d3d12_command_signature *signature = impl_from_ID3D12CommandSignature(iface);

    TRACE("iface %p, guid %s, data %p.\n", iface, debugstr_guid(guid), data);

    return vkd3d_set_private_data_interface(&signature->private_store, guid, data);
}

static HRESULT STDMETHODCALLTYPE d3d12_command_signature_SetName(ID3D12CommandSignature *iface, const WCHAR *name)
{
    struct d3d12_command_signature *signature = impl_from_ID3D12CommandSignature(iface);

    TRACE("iface %p, name %s.\n", iface, debugstr_w(name, signature->device->wchar_size));

    return name ? S_OK : E_INVALIDARG;
}

static HRESULT STDMETHODCALLTYPE d3d12_command_signature_GetDevice(ID3D12CommandSignature *iface, REFIID iid, void **device)
{
    struct d3d12_command_signature *signature = impl_from_ID3D12CommandSignature(iface);

    TRACE("iface %p, iid %s, device %p.\n", iface, debugstr_guid(iid), device);

    return d3d12_device_query_interface(signature->device, iid, device);
}

static const struct ID3D12CommandSignatureVtbl d3d12_command_signature_vtbl =
{
    /* IUnknown methods */
    d3d12_command_signature_QueryInterface,
    d3d12_command_signature_AddRef,
    d3d12_command_signature_Release,
    /* ID3D12Object methods */
    d3d12_command_signature_GetPrivateData,
    d3d12_command_signature_SetPrivateData,
    d3d12_command_signature_SetPrivateDataInterface,
    d3d12_command_signature_SetName,
    /* ID3D12DeviceChild methods */
    d3d12_command_signature_GetDevice,
};

struct d3d12_command_signature *unsafe_impl_from_ID3D12CommandSignature(ID3D12CommandSignature *iface)
{
    if (!iface)
        return NULL;
    VKD3D_ASSERT(iface->lpVtbl == &d3d12_command_signature_vtbl);
    return CONTAINING_RECORD(iface, struct d3d12_command_signature, ID3D12CommandSignature_iface);
}

HRESULT d3d12_command_signature_create(struct d3d12_device *device, const D3D12_COMMAND_SIGNATURE_DESC *desc,
        struct d3d12_command_signature **signature)
{
    struct d3d12_command_signature *object;
    unsigned int i;
    HRESULT hr;

    for (i = 0; i < desc->NumArgumentDescs; ++i)
    {
        const D3D12_INDIRECT_ARGUMENT_DESC *argument_desc = &desc->pArgumentDescs[i];
        switch (argument_desc->Type)
        {
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
            case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
            case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH:
                if (i != desc->NumArgumentDescs - 1)
                {
                    WARN("Draw/dispatch must be the last element of a command signature.\n");
                    return E_INVALIDARG;
                }
                break;
            default:
                break;
        }
    }

    if (!(object = vkd3d_malloc(sizeof(*object))))
        return E_OUTOFMEMORY;

    object->ID3D12CommandSignature_iface.lpVtbl = &d3d12_command_signature_vtbl;
    object->refcount = 1;
    object->internal_refcount = 1;

    object->desc = *desc;
    if (!(object->desc.pArgumentDescs = vkd3d_calloc(desc->NumArgumentDescs, sizeof(*desc->pArgumentDescs))))
    {
        vkd3d_free(object);
        return E_OUTOFMEMORY;
    }
    memcpy((void *)object->desc.pArgumentDescs, desc->pArgumentDescs,
            desc->NumArgumentDescs * sizeof(*desc->pArgumentDescs));

    if (FAILED(hr = vkd3d_private_store_init(&object->private_store)))
    {
        vkd3d_free((void *)object->desc.pArgumentDescs);
        vkd3d_free(object);
        return hr;
    }

    d3d12_device_add_ref(object->device = device);

    TRACE("Created command signature %p.\n", object);

    *signature = object;

    return S_OK;
}
