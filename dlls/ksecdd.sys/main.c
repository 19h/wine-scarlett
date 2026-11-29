/*
 * Copyright 2019 Austin English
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
#include <string.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "ddk/wdm.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(ksecdd);

static void put_le32( BYTE *dst, UINT32 val )
{
    dst[0] = (BYTE)(val & 0xff);
    dst[1] = (BYTE)((val >> 8) & 0xff);
    dst[2] = (BYTE)((val >> 16) & 0xff);
    dst[3] = (BYTE)((val >> 24) & 0xff);
}

static void put_le64( BYTE *dst, UINT64 val )
{
    put_le32( dst, (UINT32)(val & 0xffffffffu) );
    put_le32( dst + 4, (UINT32)(val >> 32) );
}

static void put_utf16_ascii( BYTE *dst, size_t max_bytes, const char *ascii )
{
    size_t i = 0;
    while (ascii[i] && (i + 1) * 2 <= max_bytes)
    {
        dst[i * 2] = (BYTE)ascii[i];
        dst[i * 2 + 1] = 0;
        i++;
    }
}

static NTSTATUS WINAPI ksecdd_create_close( DEVICE_OBJECT *device, IRP *irp )
{
    irp->IoStatus.Status = STATUS_SUCCESS;
    irp->IoStatus.Information = 0;
    IoCompleteRequest( irp, IO_NO_INCREMENT );
    return STATUS_SUCCESS;
}

static NTSTATUS WINAPI ksecdd_ioctl( DEVICE_OBJECT *device, IRP *irp )
{
    IO_STACK_LOCATION *irpsp = IoGetCurrentIrpStackLocation( irp );
    ULONG code = irpsp->Parameters.DeviceIoControl.IoControlCode;
    ULONG in_len = irpsp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG out_len = irpsp->Parameters.DeviceIoControl.OutputBufferLength;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    if (code == 0x00390400)
    {
        if (in_len == 104 && out_len >= 8)
        {
            status = STATUS_SUCCESS;
            info = 0;
        }
        else if (in_len == 64 && irp->AssociatedIrp.SystemBuffer && out_len >= 224)
        {
            static const UINT64 absent = ~0ull;
            BYTE *reply = irp->AssociatedIrp.SystemBuffer;
            memset( reply, 0, 224 );
            put_le32( reply + 0x00, 1 );
            put_le32( reply + 0x04, 0x00020000 );
            put_le64( reply + 0x08, 0x10 );
            put_le64( reply + 0x10, 0x18 );
            put_le64( reply + 0x18, 2 );
            put_le64( reply + 0x20, 0x50 );
            put_le64( reply + 0x28, 0x60 );
            put_le64( reply + 0x38, absent );
            put_le64( reply + 0x40, 0xa0 );
            put_le64( reply + 0x48, absent );
            put_le64( reply + 0xa0, 0xb0 );
            put_le64( reply + 0xa8, 1 );
            put_utf16_ascii( reply + 0x50, 0x10, "SHA256" );
            put_utf16_ascii( reply + 0x60, 0x40, "Microsoft Primitive Provider" );
            put_utf16_ascii( reply + 0xb0, 224 - 0xb0, "bcryptprimitives.dll" );
            info = 224;
            status = STATUS_SUCCESS;
        }
        else
        {
            status = STATUS_INVALID_PARAMETER;
        }
    }

    irp->IoStatus.Status = status;
    irp->IoStatus.Information = info;
    IoCompleteRequest( irp, IO_NO_INCREMENT );
    return status;
}

NTSTATUS WINAPI DriverEntry( DRIVER_OBJECT *driver, UNICODE_STRING *path )
{
    static const WCHAR device_nameW[] = L"\\Device\\KsecDD";
    UNICODE_STRING name;
    DEVICE_OBJECT *device;
    NTSTATUS status;

    TRACE( "(%p, %s)\n", driver, debugstr_w(path->Buffer) );

    RtlInitUnicodeString( &name, device_nameW );
    status = IoCreateDevice( driver, 0, &name, FILE_DEVICE_UNKNOWN, 0, FALSE, &device );
    if (status != STATUS_SUCCESS) return status;

    driver->MajorFunction[IRP_MJ_CREATE] = ksecdd_create_close;
    driver->MajorFunction[IRP_MJ_CLOSE] = ksecdd_create_close;
    driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = ksecdd_ioctl;
    return STATUS_SUCCESS;
}
