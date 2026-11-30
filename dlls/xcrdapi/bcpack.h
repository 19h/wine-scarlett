/*
 * Xbox Series X|S BCPack Decoder (BC1, BC3, BC4, BC5, BC6H, BC7)
 * 100% pure C, in-tree inside dlls/xcrdapi (zero external dependencies)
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

#ifndef __WINE_XCRDAPI_BCPACK_H
#define __WINE_XCRDAPI_BCPACK_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

/* Unpacks a BCPack-compressed block stream (bc = 1, 3, 4, 5, 6, or 7)
 * from src[0..src_len) into dst[0..dst_len). Returns true on success. */
bool bcpack_decode( uint8_t bc, const uint8_t *src, size_t src_len,
                    uint8_t *dst, size_t dst_len );

#endif /* __WINE_XCRDAPI_BCPACK_H */
