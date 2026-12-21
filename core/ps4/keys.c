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
/*
 * Key file reader, in the config.ini format of flatz's pkg_pfs_tool:
 *
 *   [common]
 *   sealed_key_enc_key_1=B5DAEFFF39E6D90ECA7DC5B029A8153E
 *   ; comments start with ; or #
 *
 * Keys are read from [common] (or before any section). Other sections, such
 * as pkg_pfs_tool's per-title ones, are skipped. Empty values and placeholder
 * values made of X are treated as unset; unknown names are ignored, so a full
 * pkg_pfs_tool config.ini works as is.
 */
#include "keys.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "util.h"

typedef struct {
  const char *prefix; /* name, or prefix followed by a number */
  int numbered;
} key_name_t;

static char *trim(char *s) {
  while (*s && isspace((unsigned char)*s))
    ++s;
  char *e = s + strlen(s);
  while (e > s && isspace((unsigned char)e[-1]))
    *--e = '\0';
  return s;
}

static int is_placeholder(const char *v) {
  if (!*v)
    return 1;
  for (; *v; ++v)
    if (*v != 'X' && *v != 'x')
      return 0;
  return 1;
}

/* Matches "prefix" or "prefix<number>"; returns the number (0 for an exact match), -1 otherwise. */
static int match_name(const char *name, const char *prefix, int numbered) {
  size_t n = strlen(prefix);
  if (strncasecmp(name, prefix, n))
    return -1;
  if (!numbered)
    return name[n] ? -1 : 0;
  char *end;
  long v = strtol(name + n, &end, 10);
  return (name[n] && !*end && v > 0 && v < 100) ? (int)v : -1;
}

/* Stores a known key. Returns 1 if the name is one of ours, 0 if unknown. */
static int set_key(keyset_t *ks, const char *name, const uint8_t key[16]) {
  int i;
  if ((i = match_name(name, "sealed_key_enc_key_", 1)) > 0) {
    if (i > SEALED_KEY_REVISIONS)
      return 0;
    memcpy(ks->sealed_enc[i - 1], key, 16);
    ks->have_sealed_enc |= 1u << (i - 1);
  } else if ((i = match_name(name, "sealed_key_sign_key_", 1)) > 0) {
    if (i > SEALED_KEY_REVISIONS)
      return 0;
    memcpy(ks->sealed_sign[i - 1], key, 16);
    ks->have_sealed_sign |= 1u << (i - 1);
  } else if ((i = match_name(name, "sd_content_key_", 1)) > 0) {
    if (i > CONTENT_KEY_VERSIONS)
      return 0;
    memcpy(ks->content[i - 1], key, 16);
    ks->have_content |= 1u << (i - 1);
  } else if (!match_name(name, "sd_auth_code_key", 0)) {
    memcpy(ks->auth_code, key, 16);
    ks->have_auth_code = 1;
  } else if (!match_name(name, "sd_hdr_sig_key", 0)) {
    memcpy(ks->hdr_sig, key, 16);
    ks->have_hdr_sig = 1;
  } else if (!match_name(name, "sd_hdr_data_key", 0)) {
    memcpy(ks->hdr_data, key, 16);
    ks->have_hdr_data = 1;
  } else if (!match_name(name, "open_psid_sig_key", 0)) {
    memcpy(ks->open_psid_sig, key, 16);
    ks->have_open_psid_sig = 1;
  } else if (!match_name(name, "sd_hdr_data_iv", 0)) { /* optional, zero by default */
    memcpy(ks->hdr_data_iv, key, 16);
  } else if (!match_name(name, "sd_content_iv", 0)) { /* optional, zero by default */
    memcpy(ks->content_iv, key, 16);
  } else {
    return 0;
  }
  return 1;
}

static int is_our_name(const char *name) {
  static const key_name_t names[] = {
      {"sealed_key_enc_key_", 1}, {"sealed_key_sign_key_", 1}, {"sd_content_key_", 1},
      {"sd_auth_code_key", 0},    {"sd_hdr_sig_key", 0},       {"sd_hdr_data_key", 0},
      {"open_psid_sig_key", 0},   {"sd_hdr_data_iv", 0},       {"sd_content_iv", 0},
  };
  for (size_t i = 0; i < COUNT_OF(names); ++i)
    if (match_name(name, names[i].prefix, names[i].numbered) >= 0)
      return 1;
  return 0;
}

int keys_load(const char *path, keyset_t *ks) {
  uint8_t *data = NULL;
  size_t size = 0;

  memset(ks, 0, sizeof(*ks));
  if (!read_file(path, &data, &size))
    return 0;
  int ok = keys_parse((const char *)data, size, path, ks);
  free(data);
  return ok;
}

int keys_parse(const char *src, size_t size, const char *path, keyset_t *ks) {
  char section[128] = "";
  unsigned line_no = 0, misplaced = 0;

  memset(ks, 0, sizeof(*ks));
  if (!path)
    path = "keys";
  char *text = malloc(size + 1);
  if (!text)
    return 0;
  if (size)
    memcpy(text, src, size);
  text[size] = '\0';

  for (char *line = text, *next; line && *line; line = next) {
    next = strchr(line, '\n');
    if (next)
      *next++ = '\0';
    ++line_no;
    char *s = trim(line);
    if (!*s || *s == ';' || *s == '#')
      continue;
    if (*s == '[') {
      char *e = strchr(s, ']');
      if (!e) {
        warn("%s:%u: bad section line", path, line_no);
        continue;
      }
      *e = '\0';
      snprintf(section, sizeof(section), "%s", trim(s + 1));
      continue;
    }
    char *eq = strchr(s, '=');
    if (!eq) {
      warn("%s:%u: expected name=value", path, line_no);
      continue;
    }
    *eq = '\0';
    char *name = trim(s), *value = trim(eq + 1);
    int in_common = !section[0] || !strcasecmp(section, "common");

    if (!is_our_name(name))
      continue; /* other tools' keys, e.g. pkg_pfs_tool's PKG keys */
    if (is_placeholder(value))
      continue;
    if (!in_common) {
      if (misplaced++ < 5)
        warn("%s:%u: %s is in section [%s] and is ignored; save data keys belong in [common]", path, line_no, name,
             section);
      continue;
    }
    uint8_t key[16];
    if (!parse_hex(value, key, 16)) {
      warn("%s:%u: %s is not 32 hex digits, ignored", path, line_no, name);
      continue;
    }
    set_key(ks, name, key);
  }
  free(text);
  return 1;
}
