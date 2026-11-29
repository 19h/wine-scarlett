/*
 * GameOS (Xbox Scarlett / ERA) runtime environment support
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

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#ifdef HAVE_SYS_SYSINFO_H
# include <sys/sysinfo.h>
#endif

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winternl.h"
#include "unix_private.h"
#include "wine/debug.h"
#include "wine/server.h"

WINE_DEFAULT_DEBUG_CHANNEL(gameos);

static BOOL gameos_mode_enabled;
static ULONG gameos_console_mode_val = 0x64; /* XboxSystemAnaconda (Series X) */

static size_t wlen16( const WCHAR *s )
{
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

static void init_ustr_ascii( UNICODE_STRING *ustr, WCHAR *buf, size_t max_chars, const char *ascii )
{
    size_t i = 0;
    while (ascii[i] && i + 1 < max_chars)
    {
        buf[i] = (unsigned char)ascii[i];
        i++;
    }
    buf[i] = 0;
    ustr->Buffer = buf;
    ustr->Length = (USHORT)(i * sizeof(WCHAR));
    ustr->MaximumLength = (USHORT)((i + 1) * sizeof(WCHAR));
}

BOOL is_gameos_mode(void)
{
    return gameos_mode_enabled;
}

ULONG gameos_console_mode(void)
{
    return gameos_console_mode_val;
}

NTSTATUS gameos_query( void *args )
{
    struct gameos_query_params *params = args;

    params->enabled = gameos_mode_enabled;
    params->console_mode = gameos_console_mode_val;
    return STATUS_SUCCESS;
}

/* Minimal self-contained SHA-256 for PublisherId Crockford Base32 derivation */
static void sha256_transform( UINT32 state[8], const BYTE block[64] )
{
    static const UINT32 k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
    };
    UINT32 w[64], a, b, c, d, e, f, g, h, t1, t2;
    int i;

    for (i = 0; i < 16; i++)
        w[i] = ((UINT32)block[i*4] << 24) | ((UINT32)block[i*4+1] << 16) |
               ((UINT32)block[i*4+2] << 8) | (UINT32)block[i*4+3];
    for (i = 16; i < 64; i++)
    {
        UINT32 s0 = ((w[i-15] >> 7) | (w[i-15] << 25)) ^ ((w[i-15] >> 18) | (w[i-15] << 14)) ^ (w[i-15] >> 3);
        UINT32 s1 = ((w[i-2] >> 17) | (w[i-2] << 15)) ^ ((w[i-2] >> 19) | (w[i-2] << 13)) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }

    a = state[0]; b = state[1]; c = state[2]; d = state[3];
    e = state[4]; f = state[5]; g = state[6]; h = state[7];

    for (i = 0; i < 64; i++)
    {
        UINT32 S1 = ((e >> 6) | (e << 26)) ^ ((e >> 11) | (e << 21)) ^ ((e >> 25) | (e << 7));
        UINT32 ch = (e & f) ^ ((~e) & g);
        UINT32 S0 = ((a >> 2) | (a << 30)) ^ ((a >> 13) | (a << 19)) ^ ((a >> 22) | (a << 10));
        UINT32 maj = (a & b) ^ (a & c) ^ (b & c);
        t1 = h + S1 + ch + k[i] + w[i];
        t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

static void compute_publisher_id( const WCHAR *publisher, size_t wchar_len, WCHAR out[14] )
{
    static const char alphabet[32] = "0123456789abcdefghjkmnpqrstvwxyz";
    UINT32 state[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
    };
    BYTE block[64];
    size_t byte_len = wchar_len * 2, pos = 0, i;
    UINT64 bit_len = (UINT64)byte_len * 8, prefix;
    int group;

    for (i = 0; i < wchar_len; i++)
    {
        block[pos++] = (BYTE)(publisher[i] & 0xff);
        if (pos == 64) { sha256_transform( state, block ); pos = 0; }
        block[pos++] = (BYTE)(publisher[i] >> 8);
        if (pos == 64) { sha256_transform( state, block ); pos = 0; }
    }
    block[pos++] = 0x80;
    if (pos > 56)
    {
        memset( block + pos, 0, 64 - pos );
        sha256_transform( state, block );
        pos = 0;
    }
    memset( block + pos, 0, 56 - pos );
    for (i = 0; i < 8; i++) block[56 + i] = (BYTE)(bit_len >> (56 - i * 8));
    sha256_transform( state, block );

    prefix = ((UINT64)state[0] << 32) | state[1];
    for (group = 12; group >= 0; group--)
    {
        unsigned int shift = (unsigned int)group * 5;
        unsigned int idx;
        if (shift == 0) idx = (unsigned int)((prefix << 1) & 31);
        else idx = (unsigned int)((prefix >> (shift - 1)) & 31);
        out[12 - group] = (WCHAR)alphabet[idx];
    }
    out[13] = 0;
}

static NTSTATUS create_reg_key_ascii( const char *path, HANDLE *out_key )
{
    WCHAR buf[256];
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES attr;
    ULONG disp;

    init_ustr_ascii( &name, buf, ARRAY_SIZE(buf), path );
    InitializeObjectAttributes( &attr, &name, OBJ_CASE_INSENSITIVE, 0, NULL );
    return NtCreateKey( out_key, KEY_ALL_ACCESS, &attr, 0, NULL, 0, &disp );
}

static void ensure_reg_dword( const char *key_path, const char *val_name, DWORD val, BOOL overwrite )
{
    HANDLE key;
    WCHAR vbuf[128];
    UNICODE_STRING vname;
    BYTE info_buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 16];
    ULONG retlen;

    if (create_reg_key_ascii( key_path, &key ) != STATUS_SUCCESS) return;
    init_ustr_ascii( &vname, vbuf, ARRAY_SIZE(vbuf), val_name );

    if (overwrite || NtQueryValueKey( key, &vname, KeyValuePartialInformation, info_buf,
                                      sizeof(info_buf), &retlen ) != STATUS_SUCCESS)
    {
        NtSetValueKey( key, &vname, 0, REG_DWORD, &val, sizeof(val) );
    }
    NtClose( key );
}

static void set_reg_sz_w( const char *key_path, const char *val_name, const WCHAR *str )
{
    HANDLE key;
    WCHAR vbuf[128];
    UNICODE_STRING vname;

    if (create_reg_key_ascii( key_path, &key ) != STATUS_SUCCESS) return;
    init_ustr_ascii( &vname, vbuf, ARRAY_SIZE(vbuf), val_name );

    NtSetValueKey( key, &vname, 0, REG_SZ, (void *)str, (ULONG)((wlen16( str ) + 1) * sizeof(WCHAR)) );
    NtClose( key );
}

static void set_reg_sz_ascii( const char *key_path, const char *val_name, const char *val )
{
    WCHAR wval[256];
    UNICODE_STRING dummy;
    init_ustr_ascii( &dummy, wval, ARRAY_SIZE(wval), val );
    set_reg_sz_w( key_path, val_name, wval );
}

static BOOL read_reg_sz( HANDLE key, const char *val_name, WCHAR *out, size_t out_chars )
{
    WCHAR vbuf[128];
    UNICODE_STRING vname;
    BYTE buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 1024];
    KEY_VALUE_PARTIAL_INFORMATION *info = (KEY_VALUE_PARTIAL_INFORMATION *)buf;
    ULONG retlen;
    size_t chars;

    init_ustr_ascii( &vname, vbuf, ARRAY_SIZE(vbuf), val_name );
    if (NtQueryValueKey( key, &vname, KeyValuePartialInformation, buf, sizeof(buf), &retlen ) != STATUS_SUCCESS)
        return FALSE;
    if (info->Type != REG_SZ || info->DataLength < sizeof(WCHAR)) return FALSE;
    chars = info->DataLength / sizeof(WCHAR);
    while (chars > 0 && ((const WCHAR *)info->Data)[chars - 1] == 0) chars--;
    if (chars == 0 || chars >= out_chars) return FALSE;
    memcpy( out, info->Data, chars * sizeof(WCHAR) );
    out[chars] = 0;
    return TRUE;
}

static void mount_gameconfig_and_launch_info( const WCHAR *config_nt_path )
{
    static const char gameconfig_root[] = "\\Registry\\Machine\\GAMECONFIG";
    static const char gamecore_root[]   = "\\Registry\\Machine\\Software\\Microsoft\\GameCore";
    static const char appinfo_root[]    = "\\Registry\\Machine\\Software\\Microsoft\\GameCore\\AppInfo";
    static const WCHAR neutralW[]       = {'_','n','e','u','t','r','a','l','_','_',0};
    WCHAR tbuf[128];
    UNICODE_STRING target_name, source_name;
    OBJECT_ATTRIBUTES target_attr, source_attr;
    HANDLE cfg_key;
    NTSTATUS status;

    init_ustr_ascii( &target_name, tbuf, ARRAY_SIZE(tbuf), gameconfig_root );
    InitializeObjectAttributes( &target_attr, &target_name, OBJ_CASE_INSENSITIVE, 0, NULL );

    source_name.Buffer = (WCHAR *)config_nt_path;
    source_name.Length = (USHORT)(wlen16( config_nt_path ) * sizeof(WCHAR));
    source_name.MaximumLength = source_name.Length + sizeof(WCHAR);
    InitializeObjectAttributes( &source_attr, &source_name, OBJ_CASE_INSENSITIVE, 0, NULL );

    status = NtLoadKey( &target_attr, &source_attr );
    TRACE( "NtLoadKey(%s -> HKLM\\GAMECONFIG) = %#x\n", debugstr_w(config_nt_path), status );

    set_reg_sz_ascii( gamecore_root, "SandboxId", "WINE-OFFLINE" );

    if (NtOpenKey( &cfg_key, KEY_READ, &target_attr ) == STATUS_SUCCESS)
    {
        WCHAR name[128], version[64], publisher[256], pub_id[14], identity[256];
        if (read_reg_sz( cfg_key, "Name", name, ARRAY_SIZE(name) ) &&
            read_reg_sz( cfg_key, "Version", version, ARRAY_SIZE(version) ) &&
            read_reg_sz( cfg_key, "Publisher", publisher, ARRAY_SIZE(publisher) ))
        {
            size_t nlen = wlen16( name ), vlen = wlen16( version ), ulen = ARRAY_SIZE(neutralW) - 1;
            compute_publisher_id( publisher, wlen16( publisher ), pub_id );
            if (nlen + 1 + vlen + ulen + 13 < ARRAY_SIZE(identity))
            {
                WCHAR *p = identity;
                memcpy( p, name, nlen * sizeof(WCHAR) ); p += nlen;
                *p++ = '_';
                memcpy( p, version, vlen * sizeof(WCHAR) ); p += vlen;
                memcpy( p, neutralW, ulen * sizeof(WCHAR) ); p += ulen;
                memcpy( p, pub_id, 14 * sizeof(WCHAR) );
                set_reg_sz_w( appinfo_root, "PackageIdentity", identity );
                TRACE( "Derived GameCore PackageIdentity = %s\n", debugstr_w(identity) );
            }
        }
        NtClose( cfg_key );
    }
}

void gameos_init(void)
{
    static const WCHAR prefixW[]   = {'\\','?','?','\\',0};
    static const WCHAR cfg_fileW[] = {'m','i','c','r','o','s','o','f','t','_','g','a','m','e','c','o','n','f','i','g','.','b','i','n',0};
    const char *env = getenv( "WINE_GAMEOS" );
    const char *cm_env = getenv( "WINE_GAMEOS_CONSOLE_MODE" );
    WCHAR *config_nt_path = NULL;
    BOOL has_gameconfig = FALSE;

    if (cm_env && *cm_env)
    {
        unsigned long parsed = strtoul( cm_env, NULL, 0 );
        if (parsed) gameos_console_mode_val = (ULONG)parsed;
    }

    if (env && !strcmp( env, "0" ))
    {
        gameos_mode_enabled = FALSE;
        return;
    }

    if (peb && peb->ProcessParameters && peb->ProcessParameters->ImagePathName.Buffer &&
        peb->ProcessParameters->ImagePathName.Length > 0)
    {
        const WCHAR *img = peb->ProcessParameters->ImagePathName.Buffer;
        size_t img_chars = peb->ProcessParameters->ImagePathName.Length / sizeof(WCHAR);
        size_t dir_len = img_chars;

        while (dir_len > 0 && img[dir_len - 1] != '\\' && img[dir_len - 1] != '/')
            dir_len--;

        if (dir_len > 0)
        {
            BOOL has_prefix = (dir_len >= 4 && img[0] == '\\' && img[1] == '?' && img[2] == '?' && img[3] == '\\');
            size_t pref_len = has_prefix ? 0 : 4;
            size_t cfg_len = ARRAY_SIZE(cfg_fileW) - 1;
            config_nt_path = malloc( (pref_len + dir_len + cfg_len + 1) * sizeof(WCHAR) );
            if (config_nt_path)
            {
                UNICODE_STRING ustr;
                OBJECT_ATTRIBUTES attr;
                IO_STATUS_BLOCK io;
                HANDLE h;

                if (!has_prefix) memcpy( config_nt_path, prefixW, 4 * sizeof(WCHAR) );
                memcpy( config_nt_path + pref_len, img, dir_len * sizeof(WCHAR) );
                memcpy( config_nt_path + pref_len + dir_len, cfg_fileW, (cfg_len + 1) * sizeof(WCHAR) );

                ustr.Buffer = config_nt_path;
                ustr.Length = (USHORT)((pref_len + dir_len + cfg_len) * sizeof(WCHAR));
                ustr.MaximumLength = ustr.Length + sizeof(WCHAR);
                InitializeObjectAttributes( &attr, &ustr, OBJ_CASE_INSENSITIVE, 0, NULL );
                if (NtOpenFile( &h, FILE_READ_DATA | SYNCHRONIZE, &attr, &io,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                FILE_SYNCHRONOUS_IO_NONALERT ) == STATUS_SUCCESS)
                {
                    has_gameconfig = TRUE;
                    NtClose( h );
                }
            }
        }
    }

    if ((env && strcmp( env, "0" ) != 0) || has_gameconfig)
    {
        gameos_mode_enabled = TRUE;
        TRACE( "GameOS mode enabled (env=%s, has_gameconfig=%d, ConsoleMode=%#x)\n",
               debugstr_a(env), has_gameconfig, gameos_console_mode_val );
        if (has_gameconfig && config_nt_path)
            mount_gameconfig_and_launch_info( config_nt_path );
        ensure_reg_dword( "\\Registry\\Machine\\Software\\Microsoft\\Windows NT\\CurrentVersion\\OEM",
                          "ConsoleMode", gameos_console_mode_val, FALSE );
        ensure_reg_dword( "\\Registry\\Machine\\Software\\Wine\\LicenseInformation",
                          "Kernel-ProductInfo", PRODUCT_XBOX_GAMEOS, TRUE );
    }

    free( config_nt_path );
}

/***********************************************************************
 *             NtOpenPartition   (NTDLL.@)
 */
NTSTATUS WINAPI NtOpenPartition( HANDLE *handle, ACCESS_MASK access, const OBJECT_ATTRIBUTES *attr )
{
    NTSTATUS ret;

    TRACE( "(%p, %#x, %p)\n", handle, access, attr );
    if (!handle || !attr || attr->Length != sizeof(*attr)) return STATUS_INVALID_PARAMETER;
    if (!attr->ObjectName || !attr->ObjectName->Buffer || !attr->ObjectName->Length)
        return STATUS_OBJECT_NAME_INVALID;
    *handle = 0;

    SERVER_START_REQ( open_partition )
    {
        req->access     = access;
        req->attributes = attr->Attributes;
        req->rootdir    = wine_server_obj_handle( attr->RootDirectory );
        if (attr->ObjectName)
            wine_server_add_data( req, attr->ObjectName->Buffer, attr->ObjectName->Length );
        ret = wine_server_call( req );
        *handle = wine_server_ptr_handle( reply->handle );
    }
    SERVER_END_REQ;
    return ret;
}

static void get_partition_mem_stats( ULONG_PTR *total_pages, ULONG_PTR *avail_pages, ULONG_PTR *committed_pages )
{
    ULONGLONG total_bytes = 16ull << 30;
    ULONGLONG avail_bytes = 12ull << 30;
#ifdef HAVE_SYS_SYSINFO_H
    struct sysinfo si;
    if (sysinfo( &si ) == 0)
    {
        total_bytes = (ULONGLONG)si.totalram * si.mem_unit;
        avail_bytes = (ULONGLONG)(si.freeram + si.bufferram) * si.mem_unit;
        if (avail_bytes > total_bytes) avail_bytes = total_bytes;
    }
#endif
    if (is_gameos_mode())
    {
        ULONGLONG cap = (gameos_console_mode_val == 0x60) ? (10ull << 30) : (16ull << 30);
        if (total_bytes > cap) total_bytes = cap;
        if (avail_bytes > total_bytes) avail_bytes = total_bytes;
    }
    *total_pages = (ULONG_PTR)(total_bytes / page_size);
    *avail_pages = (ULONG_PTR)(avail_bytes / page_size);
    *committed_pages = (ULONG_PTR)((total_bytes - avail_bytes) / page_size);
}

/***********************************************************************
 *             NtManagePartition   (NTDLL.@)
 */
NTSTATUS WINAPI NtManagePartition( HANDLE target, HANDLE source,
                                   MEMORY_PARTITION_INFORMATION_CLASS class,
                                   void *info, ULONG length )
{
    NTSTATUS ret;
    unsigned int partition_id = 0;

    TRACE( "(%p, %p, %u, %p, %u)\n", target, source, class, info, length );
    if (!info) return STATUS_INVALID_PARAMETER;

    SERVER_START_REQ( get_partition_info )
    {
        req->handle = wine_server_obj_handle( target );
        ret = wine_server_call( req );
        partition_id = reply->partition_id;
    }
    SERVER_END_REQ;
    if (ret) return ret;

    switch (class)
    {
    case SystemMemoryPartitionInformation:
    {
        MEMORY_PARTITION_CONFIGURATION_INFORMATION *cfg = info;
        ULONG_PTR total_pages, avail_pages, committed_pages;
        ULONG flags, node, chan;

        if (length < sizeof(*cfg)) return STATUS_INFO_LENGTH_MISMATCH;
        flags = cfg->Flags;
        node = cfg->NumaNode;
        chan = cfg->Channel;
        get_partition_mem_stats( &total_pages, &avail_pages, &committed_pages );

        memset( cfg, 0, sizeof(*cfg) );
        cfg->Flags = flags;
        cfg->NumaNode = node;
        cfg->Channel = chan;
        cfg->NumberOfNumaNodes = 1;
        cfg->ResidentAvailablePages = avail_pages;
        cfg->CommittedPages = committed_pages;
        cfg->CommitLimit = total_pages;
        cfg->PeakCommitment = committed_pages;
        cfg->TotalNumberOfPages = total_pages;
        cfg->AvailablePages = avail_pages;
        cfg->FreePages = avail_pages;
        cfg->MaximumCommitLimit = total_pages;
        cfg->PartitionId = partition_id;
        return STATUS_SUCCESS;
    }

    case SystemMemoryPartitionNodeInformation:
    {
        MEMORY_PARTITION_NODE_INFORMATION *ni = info;
        ULONG_PTR total_pages, avail_pages, committed_pages;

        if (length < sizeof(*ni) || !ni->NodePageInformation) return STATUS_INFO_LENGTH_MISMATCH;
        get_partition_mem_stats( &total_pages, &avail_pages, &committed_pages );
        ni->NumberOfNodes = 1;
        memset( ni->NodePageInformation, 0, sizeof(*ni->NodePageInformation) );
        ni->NodePageInformation[0].SmallFreePageCount = avail_pages;
        ni->NodePageInformation[0].MediumFreePageCount = avail_pages / 16;
        ni->NodePageInformation[0].LargeFreePageCount = avail_pages / 512;
        return STATUS_SUCCESS;
    }

    default:
        FIXME( "unhandled NtManagePartition class %u\n", class );
        return STATUS_INVALID_INFO_CLASS;
    }
}

/***********************************************************************
 *             NtDirectGraphicsCall   (NTDLL.@)
 */
NTSTATUS WINAPI NtDirectGraphicsCall( ULONG code, void *in_buf, ULONG in_len,
                                      void *out_buf, ULONG out_len )
{
    TRACE( "(%#x, %p, %u, %p, %u)\n", code, in_buf, in_len, out_buf, out_len );

    switch (code)
    {
    case 0x00150000: /* XMem direct transport probe */
        return is_gameos_mode() ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
    case 0x79000000: /* D3D12 direct transport probe */
        return STATUS_NOT_SUPPORTED;
    case 0x00150068: /* XvcMgmt query memory capabilities */
        if (!out_buf || out_len < sizeof(UINT64)) return STATUS_INVALID_PARAMETER;
        *(UINT64 *)out_buf = 0;
        return STATUS_SUCCESS;
    case 0x001500B8: /* XMemAllocatePhysicalPages */
    {
        UINT64 *args = in_buf;
        if (!args || in_len < 32) return STATUS_INVALID_PARAMETER;
        return gameos_alloc_physical_pages( (HANDLE)(ULONG_PTR)args[0],
                                            (ULONG_PTR *)(ULONG_PTR)args[1],
                                            (ULONG_PTR *)(ULONG_PTR)args[2] );
    }
    case 0x001500BC: /* XMemFreePhysicalPages */
    {
        UINT64 *args = in_buf;
        if (!args || in_len < 24) return STATUS_INVALID_PARAMETER;
        return gameos_free_physical_pages( (HANDLE)(ULONG_PTR)args[0],
                                           (ULONG_PTR *)(ULONG_PTR)args[1],
                                           (ULONG_PTR *)(ULONG_PTR)args[2] );
    }
    case 0x001500F0: /* XMem query allocated physical page count */
    {
        UINT64 *buf = in_buf;
        if (!buf || in_len < 16) return STATUS_INVALID_PARAMETER;
        buf[1] = gameos_query_physical_page_count( (HANDLE)(ULONG_PTR)buf[0] );
        return STATUS_SUCCESS;
    }
    default:
        FIXME( "unhandled NtDirectGraphicsCall code %#x\n", code );
        return STATUS_NOT_SUPPORTED;
    }
}
