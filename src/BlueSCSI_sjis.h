/**
 * Copyright (C) 2026 moto
 *
 * This file is part of BlueSCSI
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version. 
 * 
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details. 
 * 
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
**/
// File names between UTF-8 (SD card) and Shift_JIS (Japanese hosts such as the X68000).
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Returns 1 if src is valid UTF-8 (plain ASCII is).
int is_utf8(const char *src);

// Converts UTF-8 to Shift_JIS and returns the length. Characters outside JIS X 0208 become '?'.
// Never leaves half a character at the end when dst (dst_size bytes with the NUL) is too small.
size_t utf8_to_sjis(char *dst, size_t dst_size, const char *src);

// Converts Shift_JIS to UTF-8. Returns the length, or 0 if src is not valid or does not fit.
size_t sjis_to_utf8(char *dst, size_t dst_size, const char *src);

#ifdef __cplusplus
}
#endif
