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
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

int g_verbose = 0;

static sdtool_log_fn s_log_sink;

void sdtool_set_log(sdtool_log_fn fn) { s_log_sink = fn; }

static void vlog(int level, FILE *fp, const char *prefix, const char *fmt, va_list ap) {
  if (s_log_sink) {
    char msg[1024];
    vsnprintf(msg, sizeof(msg), fmt, ap);
    s_log_sink(level, msg);
    return;
  }
  if (prefix)
    fputs(prefix, fp);
  vfprintf(fp, fmt, ap);
  fputc('\n', fp);
}

void info(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vlog(SDTOOL_LOG_INFO, stdout, NULL, fmt, ap);
  va_end(ap);
}

void verbose(const char *fmt, ...) {
  if (!g_verbose)
    return;
  va_list ap;
  va_start(ap, fmt);
  vlog(SDTOOL_LOG_VERBOSE, stdout, NULL, fmt, ap);
  va_end(ap);
}

void warn(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vlog(SDTOOL_LOG_WARN, stderr, "warning: ", fmt, ap);
  va_end(ap);
}

void err(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vlog(SDTOOL_LOG_ERR, stderr, "error: ", fmt, ap);
  va_end(ap);
}

int read_file(const char *path, uint8_t **data, size_t *size) {
  FILE *fp = fopen(path, "rb");
  if (!fp) {
    err("cannot open %s: %s", path, strerror(errno));
    return 0;
  }
  if (fseek(fp, 0, SEEK_END) != 0) {
    err("cannot seek %s", path);
    fclose(fp);
    return 0;
  }
  long len = ftell(fp);
  if (len < 0) {
    err("cannot size %s", path);
    fclose(fp);
    return 0;
  }
  rewind(fp);
  uint8_t *buf = malloc(len ? (size_t)len : 1);
  if (!buf) {
    err("out of memory reading %s", path);
    fclose(fp);
    return 0;
  }
  if (len && fread(buf, 1, (size_t)len, fp) != (size_t)len) {
    err("cannot read %s", path);
    free(buf);
    fclose(fp);
    return 0;
  }
  fclose(fp);
  *data = buf;
  *size = (size_t)len;
  return 1;
}

int write_file(const char *path, const void *data, size_t size) {
  FILE *fp = fopen(path, "wb");
  if (!fp) {
    err("cannot create %s: %s", path, strerror(errno));
    return 0;
  }
  if (size && fwrite(data, 1, size, fp) != size) {
    err("cannot write %s", path);
    fclose(fp);
    return 0;
  }
  if (fclose(fp) != 0) {
    err("cannot close %s", path);
    return 0;
  }
  return 1;
}

#ifdef _WIN32
#include <direct.h>
#define make_dir(p) _mkdir(p)
#define is_sep(c) ((c) == '/' || (c) == '\\')
#else
#define make_dir(p) mkdir((p), 0755)
#define is_sep(c) ((c) == '/')
#endif

static int make_one_dir(const char *dir) {
  size_t n = strlen(dir);
  if (n == 0 || (n == 2 && dir[1] == ':')) /* root, or a Windows drive such as C: */
    return 1;
  if (make_dir(dir) != 0 && errno != EEXIST) {
    err("cannot create directory %s: %s", dir, strerror(errno));
    return 0;
  }
  return 1;
}

int mkdirs(const char *path) {
  char tmp[4096];
  size_t len = strlen(path);
  if (len == 0 || len >= sizeof(tmp))
    return 0;
  memcpy(tmp, path, len + 1);
  for (char *p = tmp + 1; *p; ++p) {
    if (is_sep(*p)) {
      char c = *p;
      *p = '\0';
      if (!make_one_dir(tmp))
        return 0;
      *p = c;
    }
  }
  return make_one_dir(tmp);
}

int path_join(char *out, size_t out_size, const char *a, const char *b) {
  int n = snprintf(out, out_size, "%s/%s", a, b);
  return n > 0 && (size_t)n < out_size;
}

int parse_hex(const char *s, uint8_t *out, size_t len) {
  if (strlen(s) != len * 2)
    return 0;
  for (size_t i = 0; i < len; ++i) {
    int hi = s[i * 2], lo = s[i * 2 + 1];
    if (!isxdigit(hi) || !isxdigit(lo))
      return 0;
    hi = isdigit(hi) ? hi - '0' : (tolower(hi) - 'a' + 10);
    lo = isdigit(lo) ? lo - '0' : (tolower(lo) - 'a' + 10);
    out[i] = (uint8_t)((hi << 4) | lo);
  }
  return 1;
}

void hex_str(const uint8_t *data, size_t len, char *out) {
  static const char digits[] = "0123456789ABCDEF";
  for (size_t i = 0; i < len; ++i) {
    out[i * 2] = digits[data[i] >> 4];
    out[i * 2 + 1] = digits[data[i] & 0xF];
  }
  out[len * 2] = '\0';
}

int is_zero(const void *data, size_t len) {
  const uint8_t *p = data;
  for (size_t i = 0; i < len; ++i)
    if (p[i])
      return 0;
  return 1;
}
