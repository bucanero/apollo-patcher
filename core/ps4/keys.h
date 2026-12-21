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
#ifndef SDTOOL_KEYS_H
#define SDTOOL_KEYS_H

#include "pfs_names.h"

#include <stddef.h>
#include <stdint.h>

#define SEALED_KEY_REVISIONS 10
#define CONTENT_KEY_VERSIONS 9

/* Keys loaded from a flatz-style config.ini (see keys.c and keys.ini.template). */
typedef struct {
  uint8_t sealed_enc[SEALED_KEY_REVISIONS][16]; /* sealed_key_enc_key_1..10 */
  uint8_t sealed_sign[SEALED_KEY_REVISIONS][16]; /* sealed_key_sign_key_1..10 */
  uint32_t have_sealed_enc, have_sealed_sign;    /* bit (rev-1) */

  uint8_t content[CONTENT_KEY_VERSIONS][16]; /* sd_content_key_1..9 */
  uint32_t have_content;                     /* bit (ver-1) */
  uint8_t content_iv[16]; /* sd_content_iv, zero unless set */

  uint8_t auth_code[16];     /* sd_auth_code_key */
  uint8_t hdr_sig[16];       /* sd_hdr_sig_key */
  uint8_t hdr_data[16];      /* sd_hdr_data_key */
  uint8_t hdr_data_iv[16];   /* sd_hdr_data_iv, zero unless set */
  uint8_t open_psid_sig[16]; /* open_psid_sig_key */
  int have_auth_code, have_hdr_sig, have_hdr_data, have_open_psid_sig;
} keyset_t;

int keys_load(const char *path, keyset_t *ks);
/* apollo-patcher: the same, over text already in memory. origin names it in warnings. */
int keys_parse(const char *text, size_t len, const char *origin, keyset_t *ks);

#endif
