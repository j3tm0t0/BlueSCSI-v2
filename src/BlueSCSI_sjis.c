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
#include "BlueSCSI_sjis.h"
#include "BlueSCSI_sjis_table.h"
#include <stdint.h>
#include <string.h>

static uint16_t to_sjis(uint32_t c)
{
    if (c < 0x80) return c;
    if (c >= 0xFF61 && c <= 0xFF9F) return c - 0xFF61 + 0xA1;   // half-width katakana
    switch (c)                          // characters that systems map differently
    {
        case 0x301C: return 0x8160;     // wave dash
        case 0x2016: return 0x8161;
        case 0x2212: return 0x817C;     // minus
        case 0x00A2: return 0x8191;
        case 0x00A3: return 0x8192;
        case 0x00AC: return 0x81CA;
    }
    if (c > 0xFFFF) return '?';
    for (unsigned i = 0; i < SJIS_ROWS * SJIS_COLS; i++)
    {
        if (g_sjis_table[i] == c)
        {
            unsigned lead = i / SJIS_COLS, trail = i % SJIS_COLS + 0x40;
            lead += lead < 4 ? 0x81 : lead < 28 ? 0x88 - 4 : 0xE0 - 28;
            return lead << 8 | (trail < 0x7F ? trail : trail + 1);
        }
    }
    return '?';
}

// Kana followed by a combining (semi-)voiced sound mark, as in names in decomposed form. 0: no such kana
static uint32_t compose(uint32_t base, uint32_t mark)
{
    if (base == 0x30A6 && mark == 0x3099) return 0x30F4;
    uint32_t h = base >= 0x30A0 ? base - 0x60 : base;           // katakana to hiragana
    if (h >= 0x306F && h <= 0x307B && (h - 0x306F) % 3 == 0) return base + (mark - 0x3098);
    if (mark != 0x3099) return 0;
    if (h >= 0x304B && h <= 0x3061 && (h & 1)) return base + 1;
    if (h >= 0x3064 && h <= 0x3068 && !(h & 1)) return base + 1;
    return 0;
}

// Reads one character. Bytes that are not valid UTF-8 are returned as U+FFFD one by one
static uint32_t get_utf8(const uint8_t **src)
{
    const uint8_t *s = *src;
    uint32_t c = *s++;
    int more = c < 0x80 ? 0 : c >= 0xC2 && c < 0xE0 ? 1 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xF0 && c < 0xF5 ? 3 : -1;
    if (more > 0) c &= 0x3F >> more;
    for (; more > 0 && (*s & 0xC0) == 0x80; more--) c = c << 6 | (*s++ & 0x3F);
    if (more != 0)
    {
        ++*src;
        return 0xFFFD;
    }
    *src = s;
    return c;
}

int is_utf8(const char *src)
{
    const uint8_t *s = (const uint8_t *)src;
    while (*s)
    {
        if (get_utf8(&s) == 0xFFFD) return 0;
    }
    return 1;
}

size_t utf8_to_sjis(char *dst, size_t dst_size, const char *src)
{
    const uint8_t *s = (const uint8_t *)src;
    size_t n = 0;
    while (*s)
    {
        uint32_t c = get_utf8(&s);
        const uint8_t *next = s;
        uint32_t mark = *next ? get_utf8(&next) : 0;
        if (mark == 0x3099 || mark == 0x309A)
        {
            uint32_t composed = compose(c, mark);
            if (composed)
            {
                c = composed;
                s = next;
            }
        }
        uint16_t code = to_sjis(c);
        if (n + (code > 0xFF ? 2 : 1) >= dst_size) break;
        if (code > 0xFF) dst[n++] = code >> 8;
        dst[n++] = code;
    }
    dst[n] = '\0';
    return n;
}

size_t sjis_to_utf8(char *dst, size_t dst_size, const char *src)
{
    const uint8_t *s = (const uint8_t *)src;
    size_t n = 0;
    dst[0] = '\0';
    while (*s)
    {
        uint32_t c = *s++;
        if (c >= 0xA1 && c <= 0xDF)
        {
            c += 0xFF61 - 0xA1;
        }
        else if (c >= 0x80)
        {
            int row = c >= 0x81 && c <= 0x84 ? (int)c - 0x81 : c >= 0x88 && c <= 0x9F ? (int)c - 0x88 + 4
                    : c >= 0xE0 && c <= 0xEA ? (int)c - 0xE0 + 28 : -1;
            unsigned trail = *s;
            if (row < 0 || trail < 0x40 || trail == 0x7F || trail > 0xFC) goto fail;
            s++;
            c = g_sjis_table[row * SJIS_COLS + trail - (trail > 0x7F ? 0x41 : 0x40)];
            if (c == 0) goto fail;
        }
        if (n + (c < 0x80 ? 1 : c < 0x800 ? 2 : 3) >= dst_size) goto fail;
        if (c < 0x80)
        {
            dst[n++] = c;
        }
        else if (c < 0x800)
        {
            dst[n++] = 0xC0 | c >> 6;
            dst[n++] = 0x80 | (c & 0x3F);
        }
        else
        {
            dst[n++] = 0xE0 | c >> 12;
            dst[n++] = 0x80 | (c >> 6 & 0x3F);
            dst[n++] = 0x80 | (c & 0x3F);
        }
    }
    dst[n] = '\0';
    return n;
fail:
    dst[0] = '\0';
    return 0;
}
