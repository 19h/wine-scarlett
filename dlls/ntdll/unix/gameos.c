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
#include <fcntl.h>
#include <pthread.h>
#ifdef HAVE_SCHED_H
# include <sched.h>
#endif
#include <sys/stat.h>
#ifdef HAVE_SYS_SYSINFO_H
# include <sys/sysinfo.h>
#endif

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winternl.h"
#include "unix_private.h"
#include "wine/debug.h"
#include "wine/gameos_memory.h"
#include "wine/server.h"

WINE_DEFAULT_DEBUG_CHANNEL(gameos);

static BOOL gameos_mode_enabled;
ULONG_PTR gameos_worker_mask;
static ULONG gameos_console_mode_val = WINE_GAMEOS_CONSOLE_ANACONDA;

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

static DWORD ensure_reg_dword( const char *key_path, const char *val_name, DWORD val, BOOL overwrite )
{
    HANDLE key;
    WCHAR vbuf[128];
    UNICODE_STRING vname;
    BYTE info_buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 16];
    KEY_VALUE_PARTIAL_INFORMATION *info = (KEY_VALUE_PARTIAL_INFORMATION *)info_buf;
    ULONG retlen;

    if (create_reg_key_ascii( key_path, &key ) != STATUS_SUCCESS) return val;
    init_ustr_ascii( &vname, vbuf, ARRAY_SIZE(vbuf), val_name );

    if (!overwrite && NtQueryValueKey( key, &vname, KeyValuePartialInformation, info_buf,
            sizeof(info_buf), &retlen ) == STATUS_SUCCESS && info->Type == REG_DWORD && info->DataLength == sizeof(val))
        memcpy( &val, info->Data, sizeof(val) );
    else
        NtSetValueKey( key, &vname, 0, REG_DWORD, &val, sizeof(val) );
    NtClose( key );
    return val;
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

    {
        HANDLE tok = 0;
        TOKEN_PRIVILEGES tp, prev;
        ULONG ret_len = 0;
        BOOL adjusted = FALSE;

        if (NtOpenProcessToken( NtCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok ) == STATUS_SUCCESS)
        {
            tp.PrivilegeCount = 1;
            tp.Privileges[0].Luid.LowPart = SE_RESTORE_PRIVILEGE;
            tp.Privileges[0].Luid.HighPart = 0;
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            if (NtAdjustPrivilegesToken( tok, FALSE, &tp, sizeof(prev), &prev, &ret_len ) == STATUS_SUCCESS)
                adjusted = TRUE;
        }

        status = NtLoadKey( &target_attr, &source_attr );
        TRACE( "NtLoadKey(%s -> HKLM\\GAMECONFIG) = %#x\n", debugstr_w(config_nt_path), status );

        if (tok)
        {
            if (adjusted) NtAdjustPrivilegesToken( tok, FALSE, &prev, 0, NULL, NULL );
            NtClose( tok );
        }
    }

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

static void ensure_gameos_drives( const char *game_unix_dir )
{
    char link_path[1024], target_dir[1024];
    struct stat st;

    if (!config_dir || !*config_dir) return;

    if (game_unix_dir && *game_unix_dir)
    {
        snprintf( link_path, sizeof(link_path), "%s/dosdevices/g:", config_dir );
        if (lstat( link_path, &st ) != 0)
        {
            if (symlink( game_unix_dir, link_path ) == 0)
                TRACE( "Mapped GameOS drive G: -> %s\n", game_unix_dir );
        }
    }

    snprintf( link_path, sizeof(link_path), "%s/dosdevices/t:", config_dir );
    if (lstat( link_path, &st ) != 0)
    {
        snprintf( target_dir, sizeof(target_dir), "%s/drive_t", config_dir );
        mkdir( target_dir, 0755 );
        if (symlink( "../drive_t", link_path ) == 0)
            TRACE( "Mapped GameOS scratch drive T: -> %s\n", target_dir );
    }
}

static void init_worker_mask(void)
{
#ifdef HAVE_SCHED_SETAFFINITY
    const char *opt = getenv( "WINE_GAMEOS_FAST_CORES" );
    ULONG_PTR mask;
    cpu_set_t allowed;
    unsigned int i;

    if (!opt || strcmp( opt, "1" ) || sched_getaffinity( 0, sizeof(allowed), &allowed )) return;
    mask = get_performance_core_mask();
    for (i = 0; i < sizeof(mask) * 8; ++i)
        if (!CPU_ISSET( i, &allowed )) mask &= ~((ULONG_PTR)1 << i);
    gameos_worker_mask = mask;
    TRACE( "GameOS preferred worker affinity %lx\n", (unsigned long)mask );
#endif
}

void gameos_init(void)
{
    static const WCHAR prefixW[]   = {'\\','?','?','\\',0};
    static const WCHAR cfg_fileW[] = {'m','i','c','r','o','s','o','f','t','_','g','a','m','e','c','o','n','f','i','g','.','b','i','n',0};
    const char *env = getenv( "WINE_GAMEOS" );
    const char *cm_env = getenv( "WINE_GAMEOS_CONSOLE_MODE" );
    WCHAR *config_nt_path = NULL;
    char *game_unix_dir = NULL;
    BOOL has_gameconfig = FALSE, mode_override = FALSE;

    if (cm_env && *cm_env)
    {
        char *end;
        unsigned long long parsed = strtoull( cm_env, &end, 0 );
        if (parsed && !*end && parsed <= ~(ULONG)0)
        {
            gameos_console_mode_val = (ULONG)parsed;
            mode_override = TRUE;
        }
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
                    UNICODE_STRING nt_dummy;
                    char *unix_cfg = NULL;
                    has_gameconfig = TRUE;
                    NtClose( h );
                    if (get_nt_and_unix_names( &attr, &nt_dummy, &unix_cfg, FILE_OPEN, FALSE ) == STATUS_SUCCESS && unix_cfg)
                    {
                        char *slash = strrchr( unix_cfg, '/' );
                        if (slash && slash > unix_cfg)
                        {
                            *slash = 0;
                            game_unix_dir = unix_cfg;
                        }
                        else free( unix_cfg );
                    }
                }
            }
        }
    }

    if ((env && strcmp( env, "0" ) != 0) || has_gameconfig)
    {
        gameos_console_mode_val = ensure_reg_dword(
                "\\Registry\\Machine\\Software\\Microsoft\\Windows NT\\CurrentVersion\\OEM",
                "ConsoleMode", gameos_console_mode_val, mode_override );
        gameos_mode_enabled = TRUE;
        init_worker_mask();
        TRACE( "GameOS mode enabled (env=%s, has_gameconfig=%d, ConsoleMode=%#x)\n",
               debugstr_a(env), has_gameconfig, gameos_console_mode_val );
        ensure_gameos_drives( game_unix_dir );
        if (has_gameconfig && config_nt_path)
            mount_gameconfig_and_launch_info( config_nt_path );
        ensure_reg_dword( "\\Registry\\Machine\\Software\\Wine\\LicenseInformation",
                          "Kernel-ProductInfo", PRODUCT_XBOX_GAMEOS, TRUE );
    }
    else
    {
        /* Wine's desktop can initialize the graphics driver before or after the
         * title. Sharing a directory lets the desktop take the title's locked
         * NVIDIA cache file. Select the helper directory before loading a
         * display driver, leaving the title's environment alone. */
        const char *path = getenv( "WINE_GAMEOS_HELPER_NV_CACHE" );

        if (path && path[0] == '/' && setenv( "__GL_SHADER_DISK_CACHE_PATH", path, 1 ))
            WARN( "Could not set the helper shader cache directory %s\n", debugstr_a(path) );
    }

    free( game_unix_dir );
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
        ULONGLONG cap = (gameos_console_mode_val == WINE_GAMEOS_CONSOLE_LOCKHART) ? (10ull << 30) : (16ull << 30);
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
    case 0x001500C0: /* D3D12X CopyPageMappingsX / CopyPageMappingsBatchX / ClearPageMappingsX */
        if (!in_buf || (in_len % 32) != 0) return STATUS_INVALID_PARAMETER;
        return gameos_copy_page_mappings( in_buf, in_len / 32 );
    case GAMEOS_PRIME_WATCH_SPANS:
        if (!in_buf || in_len % sizeof(struct gameos_watch_interval)) return STATUS_INVALID_PARAMETER;
        return gameos_prime_watch_spans( in_buf, in_len / sizeof(struct gameos_watch_interval) );

    case GAMEOS_QUERY_PRIVATE_DELTA:
        if (!in_buf || in_len != sizeof(struct gameos_private_delta)) return STATUS_INVALID_PARAMETER;
        return gameos_query_private_delta( in_buf );

    case GAMEOS_PEEK_PHYSICAL_MIRRORS:
    case GAMEOS_QUERY_PHYSICAL_MIRRORS:
    {
        ULONG count = in_len / sizeof(struct gameos_watch_range);
        if (!in_buf || !out_buf || !count || count > 128 || (in_len % sizeof(struct gameos_watch_range))
                || out_len != count * sizeof(struct gameos_read_epoch)) return STATUS_INVALID_PARAMETER;
        return gameos_query_physical_mirrors( in_buf, count, out_buf, code == GAMEOS_QUERY_PHYSICAL_MIRRORS );
    }

    case GAMEOS_COLLECT_WRITE_WATCH:
    case GAMEOS_COLLECT_PHYSICAL_WRITE_WATCH:
    case GAMEOS_COLLECT_PHYSICAL_WRITE_PROBES:
        if (!in_buf || in_len != sizeof(struct gameos_watch_batch)) return STATUS_INVALID_PARAMETER;
        return gameos_collect_write_watch( in_buf, code != GAMEOS_COLLECT_WRITE_WATCH,
                code == GAMEOS_COLLECT_PHYSICAL_WRITE_PROBES );
    case GAMEOS_ACQUIRE_PHYSICAL_ALIAS:
    case GAMEOS_ACQUIRE_PHYSICAL_TILES:
    case GAMEOS_ACQUIRE_PHYSICAL_TILES_BY_FRAME:
    case GAMEOS_REFRESH_PHYSICAL_TILES_BY_FRAME:
    case GAMEOS_RELEASE_PHYSICAL_ALIAS:
    case GAMEOS_CHECK_PHYSICAL_ALIAS:
        if (!in_buf || in_len != sizeof(struct gameos_physical_alias)) return STATUS_INVALID_PARAMETER;
        return gameos_physical_alias( code, in_buf, out_buf, out_len );
    case GAMEOS_CHECK_PHYSICAL_ALIASES:
        if (out_len && (!out_buf || out_len != sizeof(struct gameos_physical_alias_index)))
            return STATUS_INVALID_PARAMETER;
        return gameos_check_physical_aliases( in_buf, in_len, out_len ? out_buf : NULL );
    case GAMEOS_QUERY_PHYSICAL_ALLOCATIONS:
        if (!in_buf || in_len % sizeof(struct gameos_physical_allocation)) return STATUS_INVALID_PARAMETER;
        return gameos_query_physical_allocations( in_buf, in_len / sizeof(struct gameos_physical_allocation) );
    case GAMEOS_QUERY_PHYSICAL_MAPPINGS:
        return gameos_query_physical_mappings( in_buf, in_len, out_buf, out_len );
    case GAMEOS_VALIDATE_PHYSICAL_MAPPINGS:
    case GAMEOS_VALIDATE_PHYSICAL_WATCHES:
        if (!in_buf || in_len != sizeof(struct gameos_physical_mapping_index)
                || !out_buf || out_len != sizeof(UINT64)) return STATUS_INVALID_PARAMETER;
        return gameos_validate_physical_mappings( in_buf, out_buf, code == GAMEOS_VALIDATE_PHYSICAL_WATCHES );
    case GAMEOS_VALIDATE_PHYSICAL_WATCH_COVERAGE:
    {
        const SIZE_T header = offsetof( struct gameos_physical_watch_coverage, ranges );

        if (!in_buf || in_len < header || (in_len - header) % sizeof(struct gameos_watch_interval)
                || !out_buf || out_len != sizeof(struct gameos_physical_mapping_index)) return STATUS_INVALID_PARAMETER;
        return gameos_validate_physical_watch_coverage( in_buf,
                (in_len - header) / sizeof(struct gameos_watch_interval), out_buf );
    }
    case GAMEOS_QUERY_PHYSICAL_WRITES:
        return gameos_query_physical_writes( in_buf, in_len, NULL, 0, NULL );
    case GAMEOS_QUERY_PHYSICAL_WRITE_DELTA:
        if (!in_buf || in_len % sizeof(UINT32)) return STATUS_INVALID_PARAMETER;
        return gameos_query_physical_writes( out_buf, out_len, in_buf, in_len / sizeof(UINT32), NULL );
    case GAMEOS_QUERY_PHYSICAL_WRITE_HISTORY:
        if (!in_buf || in_len != GAMEOS_PHYSICAL_MAX_FRAMES / 8) return STATUS_INVALID_PARAMETER;
        return gameos_query_physical_writes( out_buf, out_len, NULL, 0, in_buf );
    case GAMEOS_QUERY_WATCH_ALLOCATIONS:
    case GAMEOS_QUERY_WATCH_EXTENTS:
    case GAMEOS_QUERY_PRIVATE_WATCH:
    {
        ULONG count = in_len / sizeof(struct gameos_watch_range);
        struct gameos_private_watch_epoch *epochs = NULL;

        if (!in_buf || in_len % sizeof(struct gameos_watch_range)) return STATUS_INVALID_PARAMETER;
        if (code == GAMEOS_QUERY_PRIVATE_WATCH && (out_buf || out_len))
        {
            if (!out_buf || out_len != (SIZE_T)count * sizeof(*epochs)) return STATUS_INVALID_PARAMETER;
            epochs = out_buf;
        }
        return gameos_query_watch_allocations( in_buf, count, code, epochs );
    }
    case GAMEOS_QUERY_WATCH_SLICES:
        if (!in_buf || in_len % sizeof(struct gameos_watch_sliced_range)
                || !out_buf || out_len % sizeof(struct gameos_watch_slice)) return STATUS_INVALID_PARAMETER;
        return gameos_query_watch_slices( in_buf, in_len / sizeof(struct gameos_watch_sliced_range),
                out_buf, out_len / sizeof(struct gameos_watch_slice), NULL, NULL, 0 );
    case GAMEOS_QUERY_WATCH_PLAN:
    {
        struct gameos_watch_plan *plan = in_buf;
        ULONG offset = offsetof(struct gameos_watch_plan, ranges);

        if (!plan || in_len < offset || (in_len - offset) % sizeof(plan->ranges[0])
                || !out_buf || out_len % sizeof(struct gameos_watch_slice)) return STATUS_INVALID_PARAMETER;
        return gameos_query_watch_slices( plan->ranges, (in_len - offset) / sizeof(plan->ranges[0]),
                out_buf, out_len / sizeof(struct gameos_watch_slice), plan, NULL, 0 );
    }
    case GAMEOS_QUERY_INDEXED_WATCH_PLAN:
    {
        const struct gameos_indexed_watch_plan *index = in_buf;
        const struct gameos_watch_span *spans;
        struct gameos_watch_plan *plan;
        ULONG offset = sizeof(*index) + offsetof(struct gameos_watch_plan, ranges);

        if (!index || in_len < offset || !out_buf || out_len % sizeof(struct gameos_watch_slice)
                || index->span_offset < offset || index->span_offset > in_len
                || index->span_offset % sizeof(UINT64)
                || index->range_count > (index->span_offset - offset) / sizeof(plan->ranges[0])
                || !index->span_count || index->span_count > index->range_count
                || index->span_count != (in_len - index->span_offset) / sizeof(*spans)
                || (in_len - index->span_offset) % sizeof(*spans)) return STATUS_INVALID_PARAMETER;
        plan = (struct gameos_watch_plan *)(index + 1);
        spans = (const struct gameos_watch_span *)((const char *)index + index->span_offset);
        return gameos_query_watch_slices( plan->ranges, index->range_count,
                out_buf, out_len / sizeof(struct gameos_watch_slice), plan, spans, index->span_count );
    }
    case GAMEOS_QUERY_GROUPED_WATCH_PLAN:
    {
        struct gameos_watch_plan *plan = in_buf;
        ULONG offset = offsetof(struct gameos_watch_plan, ranges), count, groups;
        SIZE_T slice_bytes;

        if (!plan || in_len < offset || (in_len - offset) % sizeof(plan->ranges[0]) || !out_buf)
            return STATUS_INVALID_PARAMETER;
        count = (in_len - offset) / sizeof(plan->ranges[0]);
        if (!count || count > out_len / (3 * sizeof(struct gameos_watch_slice))) return STATUS_INVALID_PARAMETER;
        slice_bytes = (SIZE_T)count * 3 * sizeof(struct gameos_watch_slice);
        groups = (count + GAMEOS_WATCH_GROUP_SIZE - 1) / GAMEOS_WATCH_GROUP_SIZE;
        if (out_len - slice_bytes != groups * sizeof(struct gameos_watch_group)) return STATUS_INVALID_PARAMETER;
        return gameos_query_grouped_watch_plan( plan, count, out_buf, (void *)((char *)out_buf + slice_bytes) );
    }
    case GAMEOS_PUBLISH_READBACK:
        if (!in_buf || in_len != sizeof(struct gameos_readback) || out_len) return STATUS_INVALID_PARAMETER;
        return gameos_publish_readback( in_buf );
    case GAMEOS_QUERY_SCAN_SLICES:
    {
        struct gameos_read_epoch *epochs = out_buf;
        ULONG count;

        if (!in_buf || !in_len || in_len % sizeof(struct gameos_watch_sliced_range) || !out_buf)
            return STATUS_INVALID_PARAMETER;
        count = in_len / sizeof(struct gameos_watch_sliced_range);
        if (count > out_len / sizeof(*epochs)) return STATUS_INVALID_PARAMETER;
        out_len -= count * sizeof(*epochs);
        if (out_len % sizeof(struct gameos_watch_slice)) return STATUS_INVALID_PARAMETER;
        return gameos_query_scan_slices( in_buf, count, epochs, (void *)(epochs + count),
                out_len / sizeof(struct gameos_watch_slice) );
    }
    case GAMEOS_QUERY_STAGE_RANGES:
    case GAMEOS_QUERY_READABLE_RANGES:
        if (!in_buf || in_len % sizeof(struct gameos_read_range)) return STATUS_INVALID_PARAMETER;
        if (out_buf && (!in_len || out_len != in_len / sizeof(struct gameos_read_range)
                * sizeof(struct gameos_read_epoch))) return STATUS_INVALID_PARAMETER;
        return gameos_query_readable_ranges( in_buf, in_len / sizeof(struct gameos_read_range), out_buf,
                code == GAMEOS_QUERY_STAGE_RANGES );
    case GAMEOS_BEGIN_STORAGE_WRITE:
    case GAMEOS_END_STORAGE_WRITE:
        if (!in_buf || in_len != sizeof(struct gameos_storage_write)) return STATUS_INVALID_PARAMETER;
        return gameos_storage_write( in_buf, code == GAMEOS_BEGIN_STORAGE_WRITE );
    case GAMEOS_NOTIFY_STORAGE_WRITE:
    {
        const UINT64 *args = in_buf;
        if (!args || (in_len != 2 * sizeof(*args) && in_len != 3 * sizeof(*args)))
            return STATUS_INVALID_PARAMETER;
        return gameos_notify_storage_write( args[0], args[1],
                in_len >= 3 * sizeof(*args) && args[2] != 0 );
    }
    case GAMEOS_DRAIN_TEXTURE_EVENTS:
        if (!out_buf || out_len < sizeof(struct gameos_texture_event_batch))
            return STATUS_INVALID_PARAMETER;
        return gameos_drain_texture_events( out_buf, out_len );
    case GAMEOS_ENABLE_WRITE_WATCH:
    case GAMEOS_ENABLE_PRIVATE_WATCH:
    {
        UINT64 *args = in_buf;
        if (!args || in_len < 16) return STATUS_INVALID_PARAMETER;
        return gameos_enable_write_watch( (void *)(ULONG_PTR)args[0], (SIZE_T)args[1],
                code == GAMEOS_ENABLE_PRIVATE_WATCH );
    }
    default:
        FIXME( "unhandled NtDirectGraphicsCall code %#x\n", code );
        return STATUS_NOT_SUPPORTED;
    }
}

/***********************************************************************
 * GameOS synthetic kernel devices (\Device\xvcmgmt, \Device\Scsi0,
 * \Device\CNG, \Device\KsecDD)
 */

enum gameos_device_kind
{
    GAMEOS_DEV_NONE = 0,
    GAMEOS_DEV_XVCMGMT,
    GAMEOS_DEV_SCSI0,
    GAMEOS_DEV_CNG,
    GAMEOS_DEV_KSECDD,
};

#define MAX_GAMEOS_DEVICES 64
#define MAX_XVC_INPUT_SLOTS 32

struct gameos_device_entry
{
    HANDLE                  handle;
    enum gameos_device_kind kind;
    UINT64                  cookie;
    BOOL                    registered;
    BOOL                    bound;
    IO_STATUS_BLOCK        *pending_io;
    void                   *pending_ctx;
    HANDLE                  input_events[MAX_XVC_INPUT_SLOTS];
};

static pthread_mutex_t gameos_dev_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct gameos_device_entry gameos_devices[MAX_GAMEOS_DEVICES];
static UINT64 gameos_next_cookie = 0x100;

static BOOL ustr_equals_ascii_ci( const UNICODE_STRING *ustr, const char *ascii )
{
    size_t len, i;
    if (!ustr || !ustr->Buffer) return FALSE;
    len = strlen( ascii );
    if (ustr->Length != len * sizeof(WCHAR)) return FALSE;
    for (i = 0; i < len; i++)
    {
        WCHAR c = ustr->Buffer[i];
        unsigned char a = (unsigned char)ascii[i];
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
        if (c != a) return FALSE;
    }
    return TRUE;
}

static enum gameos_device_kind classify_gameos_device( const OBJECT_ATTRIBUTES *attr )
{
    const UNICODE_STRING *name;
    if (!attr || attr->RootDirectory || !attr->ObjectName) return GAMEOS_DEV_NONE;
    name = attr->ObjectName;
    if (ustr_equals_ascii_ci( name, "\\Device\\xvcmgmt" ) ||
        ustr_equals_ascii_ci( name, "\\??\\xvcmgmt" ) ||
        ustr_equals_ascii_ci( name, "\\GLOBAL??\\xvcmgmt" ))
        return GAMEOS_DEV_XVCMGMT;
    if (ustr_equals_ascii_ci( name, "\\Device\\Scsi0" ) ||
        ustr_equals_ascii_ci( name, "\\??\\Scsi0:" ) ||
        ustr_equals_ascii_ci( name, "\\GLOBAL??\\Scsi0:" ) ||
        ustr_equals_ascii_ci( name, "\\Device\\ScsiPort0" ))
        return GAMEOS_DEV_SCSI0;
    if (ustr_equals_ascii_ci( name, "\\Device\\CNG" ))
        return GAMEOS_DEV_CNG;
    if (ustr_equals_ascii_ci( name, "\\Device\\KsecDD" ))
        return GAMEOS_DEV_KSECDD;
    return GAMEOS_DEV_NONE;
}

static struct gameos_device_entry *find_gameos_device_locked( HANDLE handle )
{
    int i;
    for (i = 0; i < MAX_GAMEOS_DEVICES; i++)
        if (gameos_devices[i].kind != GAMEOS_DEV_NONE && gameos_devices[i].handle == handle)
            return &gameos_devices[i];
    return NULL;
}

void gameos_on_close_handle( HANDLE handle )
{
    struct gameos_device_entry *entry;
    int i;

    if (!handle) return;
    pthread_mutex_lock( &gameos_dev_mutex );
    entry = find_gameos_device_locked( handle );
    if (entry)
    {
        for (i = 0; i < MAX_XVC_INPUT_SLOTS; i++)
            entry->input_events[i] = 0;
        memset( entry, 0, sizeof(*entry) );
    }
    pthread_mutex_unlock( &gameos_dev_mutex );
}

NTSTATUS gameos_try_open_device( HANDLE *handle, ACCESS_MASK access, OBJECT_ATTRIBUTES *attr,
                                 IO_STATUS_BLOCK *io, ULONG disposition, ULONG options )
{
    enum gameos_device_kind kind = classify_gameos_device( attr );
    int fd, i;
    NTSTATUS status;
    HANDLE h = 0;

    if (kind == GAMEOS_DEV_NONE) return STATUS_NOT_SUPPORTED;
    if (!handle || !io) return STATUS_INVALID_PARAMETER;

    fd = open( "/dev/null", O_RDWR );
    if (fd < 0) return STATUS_INSUFFICIENT_RESOURCES;
    status = wine_server_fd_to_handle( fd, access | SYNCHRONIZE, attr->Attributes, &h );
    close( fd );
    if (status != STATUS_SUCCESS) return status;

    pthread_mutex_lock( &gameos_dev_mutex );
    for (i = 0; i < MAX_GAMEOS_DEVICES; i++)
    {
        if (gameos_devices[i].kind == GAMEOS_DEV_NONE)
        {
            memset( &gameos_devices[i], 0, sizeof(gameos_devices[i]) );
            gameos_devices[i].handle = h;
            gameos_devices[i].kind = kind;
            gameos_devices[i].cookie = ++gameos_next_cookie;
            break;
        }
    }
    pthread_mutex_unlock( &gameos_dev_mutex );

    if (i == MAX_GAMEOS_DEVICES)
    {
        NtClose( h );
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    *handle = h;
    io->Status = STATUS_SUCCESS;
    io->Information = FILE_OPENED;
    TRACE( "opened synthetic GameOS device %s -> handle %p (kind=%d)\n",
           debugstr_us(attr->ObjectName), h, kind );
    return STATUS_SUCCESS;
}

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

static NTSTATUS fill_urandom( void *out, ULONG size )
{
    int fd = open( "/dev/urandom", O_RDONLY );
    ULONG done = 0;
    if (fd < 0) return STATUS_UNSUCCESSFUL;
    while (done < size)
    {
        ssize_t r = virtual_locked_read( fd, (BYTE *)out + done, size - done );
        if (r <= 0) { close( fd ); return STATUS_UNSUCCESSFUL; }
        done += (ULONG)r;
    }
    close( fd );
    return STATUS_SUCCESS;
}

static void write_ksecdd_sha256_reply( BYTE reply[224] )
{
    static const UINT64 absent = ~0ull;
    memset( reply, 0, 224 );
    put_le32( reply + 0x00, 1 );
    put_le32( reply + 0x04, 0x00020000 );
    put_le64( reply + 0x08, 0x10 );   /* reference array */
    put_le64( reply + 0x10, 0x18 );   /* reference */
    put_le64( reply + 0x18, 2 );      /* BCRYPT_HASH_INTERFACE */
    put_le64( reply + 0x20, 0x50 );   /* algorithm name */
    put_le64( reply + 0x28, 0x60 );   /* provider name */
    put_le64( reply + 0x38, absent ); /* property array */
    put_le64( reply + 0x40, 0xa0 );   /* user-mode image */
    put_le64( reply + 0x48, absent ); /* kernel-mode image */
    put_le64( reply + 0xa0, 0xb0 );   /* user-mode image name */
    put_le64( reply + 0xa8, 1 );      /* image flags */
    put_utf16_ascii( reply + 0x50, 0x10, "SHA256" );
    put_utf16_ascii( reply + 0x60, 0x40, "Microsoft Primitive Provider" );
    put_utf16_ascii( reply + 0xb0, 224 - 0xb0, "bcryptprimitives.dll" );
}

NTSTATUS gameos_device_ioctl( HANDLE handle, HANDLE event, PIO_APC_ROUTINE apc, void *apc_context,
                              IO_STATUS_BLOCK *io, ULONG code, void *in_buffer, ULONG in_size,
                              void *out_buffer, ULONG out_size )
{
    struct gameos_device_entry *entry;
    enum gameos_device_kind kind;
    NTSTATUS status = STATUS_SUCCESS;
    ULONG_PTR info = 0;

    pthread_mutex_lock( &gameos_dev_mutex );
    entry = find_gameos_device_locked( handle );
    if (!entry)
    {
        pthread_mutex_unlock( &gameos_dev_mutex );
        return STATUS_NOT_SUPPORTED;
    }
    kind = entry->kind;

    switch (kind)
    {
    case GAMEOS_DEV_CNG:
        pthread_mutex_unlock( &gameos_dev_mutex );
        if (code != 0x00390008 || !out_buffer || out_size == 0)
            return STATUS_INVALID_DEVICE_REQUEST;
        status = fill_urandom( out_buffer, out_size );
        if (status == STATUS_SUCCESS) info = out_size;
        break;

    case GAMEOS_DEV_KSECDD:
        pthread_mutex_unlock( &gameos_dev_mutex );
        if (code != 0x00390400) return STATUS_INVALID_DEVICE_REQUEST;
        if (in_size == 104 && out_size >= 8)
        {
            /* Watch registration */
            info = 0;
            status = STATUS_SUCCESS;
        }
        else if (in_size == 64 && out_buffer && out_size >= 224)
        {
            write_ksecdd_sha256_reply( (BYTE *)out_buffer );
            info = 224;
            status = STATUS_SUCCESS;
        }
        else
        {
            status = STATUS_INVALID_PARAMETER;
        }
        break;

    case GAMEOS_DEV_SCSI0:
        pthread_mutex_unlock( &gameos_dev_mutex );
        if (code != 0x0004D008 || !in_buffer || !out_buffer || in_size < 28 || out_size < 28)
            return STATUS_INVALID_DEVICE_REQUEST;
        {
            UINT32 hdr_len, ctrl_code;
            BYTE hdr[28];
            memcpy( hdr, in_buffer, 28 );
            memcpy( &hdr_len, hdr, 4 );
            memcpy( &ctrl_code, hdr + 16, 4 );
            if (hdr_len != 28 || ctrl_code != 0x7800000C)
                return STATUS_INVALID_DEVICE_REQUEST;
            memcpy( hdr + 4, "MSFT_XVD", 8 );
            memset( hdr + 20, 0, 4 );
            memcpy( out_buffer, hdr, 28 );
            info = 28;
            status = STATUS_SUCCESS;
        }
        break;

    case GAMEOS_DEV_XVCMGMT:
        switch (code)
        {
        case 0x00150068: /* QUERY_MEMORY_CAPABILITIES */
            pthread_mutex_unlock( &gameos_dev_mutex );
            if (!out_buffer || out_size < sizeof(UINT64)) return STATUS_INVALID_PARAMETER;
            *(UINT64 *)out_buffer = 0;
            info = sizeof(UINT64);
            break;

        case 0x001500B8: /* XMemAllocatePhysicalPages */
            pthread_mutex_unlock( &gameos_dev_mutex );
            if (!in_buffer || in_size < 32) return STATUS_INVALID_PARAMETER;
            {
                UINT64 *args = in_buffer;
                status = gameos_alloc_physical_pages( (HANDLE)(ULONG_PTR)args[0],
                                                      (ULONG_PTR *)(ULONG_PTR)args[1],
                                                      (ULONG_PTR *)(ULONG_PTR)args[2] );
            }
            break;

        case 0x001500BC: /* XMemFreePhysicalPages */
            pthread_mutex_unlock( &gameos_dev_mutex );
            if (!in_buffer || in_size < 24) return STATUS_INVALID_PARAMETER;
            {
                UINT64 *args = in_buffer;
                status = gameos_free_physical_pages( (HANDLE)(ULONG_PTR)args[0],
                                                     (ULONG_PTR *)(ULONG_PTR)args[1],
                                                     (ULONG_PTR *)(ULONG_PTR)args[2] );
            }
            break;

        case 0x001500F0: /* Query allocated physical page count */
            pthread_mutex_unlock( &gameos_dev_mutex );
            if (!in_buffer || in_size < 16) return STATUS_INVALID_PARAMETER;
            {
                UINT64 *buf = in_buffer;
                buf[1] = gameos_query_physical_page_count( (HANDLE)(ULONG_PTR)buf[0] );
            }
            break;

        case 0x00150098: /* QUEUE_REGISTER */
            if (in_size != 32 || out_size < 8 || !out_buffer || entry->registered)
            {
                pthread_mutex_unlock( &gameos_dev_mutex );
                return STATUS_INVALID_PARAMETER;
            }
            entry->registered = TRUE;
            entry->bound = FALSE;
            *(UINT64 *)out_buffer = entry->cookie;
            info = 8;
            pthread_mutex_unlock( &gameos_dev_mutex );
            break;

        case 0x001500A0: /* QUEUE_BIND */
            if (in_size != 8 || !in_buffer || !entry->registered || entry->bound)
            {
                pthread_mutex_unlock( &gameos_dev_mutex );
                return STATUS_INVALID_PARAMETER;
            }
            if (*(const UINT64 *)in_buffer != entry->cookie)
            {
                pthread_mutex_unlock( &gameos_dev_mutex );
                return STATUS_INVALID_HANDLE;
            }
            entry->bound = TRUE;
            pthread_mutex_unlock( &gameos_dev_mutex );
            break;

        case 0x001500AC: /* QUEUE_RECEIVE */
            if (in_size != 8 || !in_buffer || !entry->bound || entry->pending_io ||
                out_size == 0 || out_size > 0x4000)
            {
                pthread_mutex_unlock( &gameos_dev_mutex );
                return STATUS_INVALID_PARAMETER;
            }
            if (*(const UINT64 *)in_buffer != entry->cookie)
            {
                pthread_mutex_unlock( &gameos_dev_mutex );
                return STATUS_INVALID_HANDLE;
            }
            entry->pending_io = io;
            entry->pending_ctx = apc_context;
            pthread_mutex_unlock( &gameos_dev_mutex );
            if (io)
            {
                io->Status = STATUS_PENDING;
                io->Information = 0;
            }
            return STATUS_PENDING;

        case 0x001500B0: /* QUEUE_UNREGISTER */
        case 0x001500F4: /* QUEUE_DISCONNECT */
            if (in_size != 8 || !in_buffer || !entry->registered)
            {
                pthread_mutex_unlock( &gameos_dev_mutex );
                return STATUS_INVALID_PARAMETER;
            }
            if (*(const UINT64 *)in_buffer != entry->cookie)
            {
                pthread_mutex_unlock( &gameos_dev_mutex );
                return STATUS_INVALID_HANDLE;
            }
            if (code == 0x001500F4)
            {
                pthread_mutex_unlock( &gameos_dev_mutex );
                return STATUS_CONNECTION_ABORTED;
            }
            entry->registered = FALSE;
            entry->bound = FALSE;
            pthread_mutex_unlock( &gameos_dev_mutex );
            break;

        case 0x0015008C: /* INPUT_EVENT_REGISTER */
            if (in_size != 8 || out_size < 2 || !in_buffer || !out_buffer)
            {
                pthread_mutex_unlock( &gameos_dev_mutex );
                return STATUS_INVALID_PARAMETER;
            }
            {
                HANDLE ev = (HANDLE)(ULONG_PTR)*(const UINT64 *)in_buffer;
                int slot = -1, j;
                for (j = 1; j < MAX_XVC_INPUT_SLOTS; j++)
                    if (!entry->input_events[j]) { slot = j; break; }
                if (slot < 0)
                {
                    pthread_mutex_unlock( &gameos_dev_mutex );
                    return STATUS_INSUFFICIENT_RESOURCES;
                }
                entry->input_events[slot] = ev;
                *(UINT16 *)out_buffer = (UINT16)slot;
                info = 2;
                pthread_mutex_unlock( &gameos_dev_mutex );
            }
            break;

        case 0x00150090: /* INPUT_EVENT_UNREGISTER */
            if (in_size != 2 || !in_buffer)
            {
                pthread_mutex_unlock( &gameos_dev_mutex );
                return STATUS_INVALID_PARAMETER;
            }
            {
                UINT16 slot = *(const UINT16 *)in_buffer;
                if (slot < MAX_XVC_INPUT_SLOTS) entry->input_events[slot] = 0;
                pthread_mutex_unlock( &gameos_dev_mutex );
            }
            break;

        case 0x00150084: /* INPUT_EVENT_NEXT */
            if (in_size != 2 || out_size < 16 || !in_buffer || !out_buffer)
            {
                pthread_mutex_unlock( &gameos_dev_mutex );
                return STATUS_INVALID_PARAMETER;
            }
            {
                UINT16 slot = *(const UINT16 *)in_buffer;
                BOOL valid = (slot > 0 && slot < MAX_XVC_INPUT_SLOTS && entry->input_events[slot] != 0);
                pthread_mutex_unlock( &gameos_dev_mutex );
                status = valid ? STATUS_NO_MORE_ENTRIES : STATUS_INVALID_PARAMETER;
            }
            break;

        default:
            pthread_mutex_unlock( &gameos_dev_mutex );
            FIXME( "unhandled XvcMgmt IOCTL %#x\n", code );
            return STATUS_INVALID_DEVICE_REQUEST;
        }
        break;

    default:
        pthread_mutex_unlock( &gameos_dev_mutex );
        return STATUS_NOT_SUPPORTED;
    }

    if (io)
    {
        io->Status = status;
        io->Information = info;
    }
    if (status == STATUS_SUCCESS && event)
        NtSetEvent( event, NULL );
    return status;
}

NTSTATUS gameos_cancel_io( HANDLE handle, IO_STATUS_BLOCK *io, IO_STATUS_BLOCK *io_status )
{
    struct gameos_device_entry *entry;
    IO_STATUS_BLOCK *pending_io;
    void *pending_ctx;

    pthread_mutex_lock( &gameos_dev_mutex );
    entry = find_gameos_device_locked( handle );
    if (!entry)
    {
        pthread_mutex_unlock( &gameos_dev_mutex );
        return STATUS_NOT_SUPPORTED;
    }
    if (!entry->pending_io || (io && entry->pending_io != io))
    {
        pthread_mutex_unlock( &gameos_dev_mutex );
        return STATUS_NOT_FOUND;
    }
    pending_io = entry->pending_io;
    pending_ctx = entry->pending_ctx;
    entry->pending_io = NULL;
    entry->pending_ctx = NULL;
    pthread_mutex_unlock( &gameos_dev_mutex );

    pending_io->Status = STATUS_CANCELLED;
    pending_io->Information = 0;

    SERVER_START_REQ( add_fd_completion )
    {
        req->handle      = wine_server_obj_handle( handle );
        req->cvalue      = (ULONG_PTR)pending_ctx;
        req->status      = STATUS_CANCELLED;
        req->information = 0;
        req->async       = TRUE;
        wine_server_call( req );
    }
    SERVER_END_REQ;

    if (io_status)
    {
        io_status->Status = STATUS_SUCCESS;
        io_status->Information = 0;
    }
    return STATUS_SUCCESS;
}
