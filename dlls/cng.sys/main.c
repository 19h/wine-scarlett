/*
 * CNG driver
 *
 * Copyright 2025 Alexandre Julliard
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

#include <stdarg.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winternl.h"
#include "ddk/wdm.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(cng);

static NTSTATUS WINAPI cng_create_close( DEVICE_OBJECT *device, IRP *irp )
{
    irp->IoStatus.Status = STATUS_SUCCESS;
    irp->IoStatus.Information = 0;
    IoCompleteRequest( irp, IO_NO_INCREMENT );
    return STATUS_SUCCESS;
}

static NTSTATUS WINAPI cng_ioctl( DEVICE_OBJECT *device, IRP *irp )
{
    IO_STACK_LOCATION *irpsp = IoGetCurrentIrpStackLocation( irp );
    ULONG code = irpsp->Parameters.DeviceIoControl.IoControlCode;
    ULONG out_len = irpsp->Parameters.DeviceIoControl.OutputBufferLength;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    if (code == 0x00390008 && irp->AssociatedIrp.SystemBuffer && out_len)
    {
        static ULONG seed = 0x9e3779b9;
        BYTE *buf = irp->AssociatedIrp.SystemBuffer;
        ULONG i;
        for (i = 0; i < out_len; i++)
            buf[i] = (BYTE)(RtlRandomEx( &seed ) & 0xff);
        info = out_len;
        status = STATUS_SUCCESS;
    }

    irp->IoStatus.Status = status;
    irp->IoStatus.Information = info;
    IoCompleteRequest( irp, IO_NO_INCREMENT );
    return status;
}

NTSTATUS WINAPI DriverEntry( DRIVER_OBJECT *driver, UNICODE_STRING *path )
{
    static const WCHAR device_nameW[] = L"\\Device\\CNG";
    UNICODE_STRING name;
    DEVICE_OBJECT *device;
    NTSTATUS status;

    RtlInitUnicodeString( &name, device_nameW );
    status = IoCreateDevice( driver, 0, &name, FILE_DEVICE_UNKNOWN, 0, FALSE, &device );
    if (status != STATUS_SUCCESS) return status;

    driver->MajorFunction[IRP_MJ_CREATE] = cng_create_close;
    driver->MajorFunction[IRP_MJ_CLOSE] = cng_create_close;
    driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = cng_ioctl;
    return STATUS_SUCCESS;
}
