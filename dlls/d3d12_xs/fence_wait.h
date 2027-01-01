/*
 * Scarlett private queue fence waits
 *
 * Copyright 2027 Wine GameOS contributors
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


#ifndef __WINE_XS_FENCE_WAIT_H
#define __WINE_XS_FENCE_WAIT_H

#include "winternl.h"
#include "vkd3d.h"

static HRESULT xs_wake_fence_waiter(HANDLE cookie)
{
    InterlockedExchange((LONG *)cookie, 1);
    RtlWakeAddressSingle(cookie);
    return S_OK;
}

/* Private queue fences advance monotonically. A timed-out D3D12 event
 * registration can outlive both its wait and the numeric handle. Use one
 * cancellable notification per wait instead. vkd3d removes it under the
 * same lock that executes the callback, so even a racing wake has finished
 * using the stack before we return. */
static inline DWORD xs_wait_timed_fence(ID3D12Fence *fence, UINT64 value, DWORD timeout,
        PFN_vkd3d_fence_set_completion_callback notify)
{
    ULONGLONG deadline = GetTickCount64() + timeout;
    LONG reached = 0, zero = 0;
    UINT64 completed;
    HRESULT hr;

    hr = notify ? notify(fence, value, &reached, xs_wake_fence_waiter, TRUE) : E_NOTIMPL;
    if (hr == S_OK)
    {
        while (!ReadAcquire(&reached))
        {
            ULONGLONG now = GetTickCount64();
            LARGE_INTEGER interval;
            NTSTATUS status;

            if (now >= deadline) break;
            interval.QuadPart = -10000LL * (LONGLONG)(deadline - now);
            status = RtlWaitOnAddress(&reached, &zero, sizeof(zero), &interval);
            if (status) break;
        }
        notify(fence, value, &reached, xs_wake_fence_waiter, FALSE);
    }
    else if (FAILED(hr))
    {
        /* Foreign fences and backends without cancellable notifications. */
        while (ID3D12Fence_GetCompletedValue(fence) < value && GetTickCount64() < deadline)
            Sleep(1);
    }

    /* Removal also wakes waiters, without completing the queued work. */
    completed = ID3D12Fence_GetCompletedValue(fence);
    if (completed == ~(UINT64)0) return WAIT_FAILED;
    return completed >= value ? WAIT_OBJECT_0 : WAIT_TIMEOUT;
}

#endif
