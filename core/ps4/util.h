/*
 * sdtool - PS4 save data container tool
 * Copyright (C) 2026 Damián Parrino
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
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef SDTOOL_UTIL_H
#define SDTOOL_UTIL_H

#include "pfs_names.h"

#include <stddef.h>
#include <stdint.h>

#define COUNT_OF(x) (sizeof(x) / sizeof((x)[0]))

extern int g_verbose;

/* MinGW checks plain "printf" formats against the old msvcrt rules (no %zu). */
#ifdef __MINGW32__
#define SDTOOL_PRINTF(f, a) __attribute__((format(gnu_printf, f, a)))
#else
#define SDTOOL_PRINTF(f, a) __attribute__((format(printf, f, a)))
#endif

void info(const char *fmt, ...) SDTOOL_PRINTF(1, 2);
void verbose(const char *fmt, ...) SDTOOL_PRINTF(1, 2);
void warn(const char *fmt, ...) SDTOOL_PRINTF(1, 2);
void err(const char *fmt, ...) SDTOOL_PRINTF(1, 2);

/*
 * apollo-patcher: where the four above go. With no sink they print as sdtool
 * does (info and verbose to stdout, warnings and errors to stderr); a front-end
 * sets one to put them in its own log instead.
 */
enum { SDTOOL_LOG_INFO = 0, SDTOOL_LOG_VERBOSE, SDTOOL_LOG_WARN, SDTOOL_LOG_ERR };
typedef void (*sdtool_log_fn)(int level, const char *msg);
void sdtool_set_log(sdtool_log_fn fn);

int read_file(const char *path, uint8_t **data, size_t *size);
int write_file(const char *path, const void *data, size_t size);
int mkdirs(const char *path);
int path_join(char *out, size_t out_size, const char *a, const char *b);

int parse_hex(const char *s, uint8_t *out, size_t len);
void hex_str(const uint8_t *data, size_t len, char *out); /* out needs len*2+1 */

int is_zero(const void *data, size_t len);

static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }
static inline void wr32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}
static inline void wr64(uint8_t *p, uint64_t v) {
  wr32(p, (uint32_t)v);
  wr32(p + 4, (uint32_t)(v >> 32));
}

#endif
