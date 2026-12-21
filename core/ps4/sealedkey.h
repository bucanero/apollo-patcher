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
#ifndef SDTOOL_SEALEDKEY_H
#define SDTOOL_SEALEDKEY_H

#include <stddef.h>
#include <stdint.h>

#include "keys.h"

#define SEALED_KEY_SIZE 0x60

/*
 * Sealed key file (the 96-byte <save>.bin):
 *   0x00 magic "pfsSKKey"
 *   0x08 u16 revision (1..10) + padding
 *   0x10 IV
 *   0x20 encrypted 32-byte master key (AES-128-CBC, KEY_ENC_KEY[rev])
 *   0x40 HMAC-SHA256(KEY_SIGN_KEY[rev], bytes 0x00..0x40)
 */
int sealedkey_unseal(const keyset_t *ks, const uint8_t *data, size_t size, uint8_t mkey[32], int *revision);

/* Makes a new sealed key for revision rev around a random master key. */
int sealedkey_create(const keyset_t *ks, int rev, uint8_t mkey[32], uint8_t out[SEALED_KEY_SIZE]);

/* Sealed key revision the console pairs with a content key version (revision = version + 1). */
int sealedkey_rev_for_key_ver(int key_ver);

#endif
