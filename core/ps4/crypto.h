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
#ifndef SDTOOL_CRYPTO_H
#define SDTOOL_CRYPTO_H

#include "pfs_names.h"

#include <stddef.h>
#include <stdint.h>

#include <mbedtls/aes.h>

/*
 * Thin wrappers over mbedtls's classic API (mbedtls 2.x, including the 2.28
 * LTS branch, and 3.x). mbedtls 4.x removed this API and is not supported.
 */

int crypto_init(void);

/*
 * Random bytes, only needed by "create". By default they come from mbedtls's
 * CTR-DRBG seeded from its platform entropy source. Platforms without one
 * (game consoles) can build with -DSDTOOL_PLATFORM_RANDOM and provide
 *   int sdtool_platform_random(uint8_t *buf, size_t len);  (returns 1 on success)
 */
int crypto_random(uint8_t *buf, size_t len);

/*
 * pkg_pfs_tool's aes_{en,de}crypt_cbc_cts: plain CBC over the whole 16-byte
 * blocks, then any tail is XORed with E(last ciphertext block). No block swap.
 * iv may be NULL (zero IV). in and out may alias.
 */
int aes_cbc_cts(const uint8_t *key, size_t key_len, int encrypt, const uint8_t *iv, const uint8_t *in,
                uint8_t *out, size_t len);

/* AES-128-XTS with the PFS key order (data key, tweak key). */
typedef struct {
  mbedtls_aes_xts_context enc, dec;
} xts_t;

int xts_init(xts_t *x, const uint8_t tweak_key[16], const uint8_t data_key[16]);
void xts_free(xts_t *x);
/* Process one sector in place; len must be a multiple of 16. */
int xts_sector(xts_t *x, int encrypt, uint64_t sector, uint8_t *buf, size_t len);

/* AES-CMAC (RFC 4493), built on AES-ECB so it does not need MBEDTLS_CMAC_C. */
int aes_cmac(const uint8_t *key, size_t key_len, const void *data, size_t len, uint8_t out[16]);

/* An HMAC-SHA256 key kept for repeated use. */
typedef struct {
  uint8_t key[64];
  size_t len;
} hmac_key_t;

int hmac_key_load(hmac_key_t *k, const uint8_t *key, size_t key_len);
void hmac_key_free(hmac_key_t *k);
int hmac_sha256_k(const hmac_key_t *k, const void *data, size_t len, uint8_t out[32]);
int hmac_sha256(const uint8_t *key, size_t key_len, const void *data, size_t len, uint8_t out[32]);

#endif
