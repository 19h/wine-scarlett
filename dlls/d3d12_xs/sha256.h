/*
 * Minimal SHA-256 (FIPS 180-4)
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

#ifndef __XS_SHA256_H
#define __XS_SHA256_H

#include <stddef.h>

void xs_sha256(const void *data, size_t size, unsigned char digest[32]);
void xs_sha256_hex(const void *data, size_t size, char hex[65]);

#endif /* __XS_SHA256_H */
