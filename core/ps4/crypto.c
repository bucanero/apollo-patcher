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
#include "crypto.h"

#include <string.h>

#include <mbedtls/md.h>
#include <mbedtls/version.h>

#ifndef SDTOOL_PLATFORM_RANDOM
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#endif

#include "util.h"

#if MBEDTLS_VERSION_MAJOR < 2 || MBEDTLS_VERSION_MAJOR > 3
#error "sdtool needs mbedtls 2.x or 3.x (mbedtls 4 removed the API it uses)"
#endif
#if !defined(MBEDTLS_CIPHER_MODE_CBC) || !defined(MBEDTLS_CIPHER_MODE_XTS)
#error "sdtool needs mbedtls built with MBEDTLS_CIPHER_MODE_CBC and MBEDTLS_CIPHER_MODE_XTS"
#endif

int crypto_init(void) { return 1; }

/* ------------------------------------------------------------- random ---- */

#ifdef SDTOOL_PLATFORM_RANDOM
int sdtool_platform_random(uint8_t *buf, size_t len);

int crypto_random(uint8_t *buf, size_t len) {
  if (!sdtool_platform_random(buf, len)) {
    err("random generation failed");
    return 0;
  }
  return 1;
}
#else
static mbedtls_entropy_context s_entropy;
static mbedtls_ctr_drbg_context s_drbg;
static int s_drbg_ready;

int crypto_random(uint8_t *buf, size_t len) {
  static const char pers[] = "sdtool";
  if (!s_drbg_ready) {
    mbedtls_entropy_init(&s_entropy);
    mbedtls_ctr_drbg_init(&s_drbg);
    if (mbedtls_ctr_drbg_seed(&s_drbg, mbedtls_entropy_func, &s_entropy, (const unsigned char *)pers,
                              sizeof(pers) - 1) != 0) {
      err("cannot seed the random generator");
      return 0;
    }
    s_drbg_ready = 1;
  }
  while (len) { /* the DRBG hands out at most MBEDTLS_CTR_DRBG_MAX_REQUEST bytes per call */
    size_t n = len < 256 ? len : 256;
    if (mbedtls_ctr_drbg_random(&s_drbg, buf, n) != 0) {
      err("random generation failed");
      return 0;
    }
    buf += n;
    len -= n;
  }
  return 1;
}
#endif

/* ------------------------------------------------------------ AES-CBC ---- */

int aes_cbc_cts(const uint8_t *key, size_t key_len, int encrypt, const uint8_t *iv, const uint8_t *in,
                uint8_t *out, size_t len) {
  mbedtls_aes_context ecb, cbc;
  uint8_t chain[16], tail[16];
  size_t full = len / 16 * 16;
  int ok = 0;

  if (len == 0)
    return 0;
  mbedtls_aes_init(&ecb);
  mbedtls_aes_init(&cbc);
  if (iv)
    memcpy(chain, iv, 16);
  else
    memset(chain, 0, 16);

  /* CBC over the full blocks; chain ends up as the last ciphertext block. */
  if (full) {
    int r = encrypt ? mbedtls_aes_setkey_enc(&cbc, key, (unsigned)key_len * 8)
                    : mbedtls_aes_setkey_dec(&cbc, key, (unsigned)key_len * 8);
    if (r || mbedtls_aes_crypt_cbc(&cbc, encrypt ? MBEDTLS_AES_ENCRYPT : MBEDTLS_AES_DECRYPT, full, chain, in, out))
      goto done;
  }
  /* Residual tail: XOR with E(last ciphertext block), as flatz does. */
  if (len > full) {
    if (mbedtls_aes_setkey_enc(&ecb, key, (unsigned)key_len * 8) ||
        mbedtls_aes_crypt_ecb(&ecb, MBEDTLS_AES_ENCRYPT, chain, tail))
      goto done;
    for (size_t i = 0; i < len - full; ++i)
      out[full + i] = in[full + i] ^ tail[i];
  }
  ok = 1;

done:
  if (!ok)
    err("AES-CBC failed");
  mbedtls_aes_free(&ecb);
  mbedtls_aes_free(&cbc);
  return ok;
}

/* ------------------------------------------------------------ AES-XTS ---- */

int xts_init(xts_t *x, const uint8_t tweak_key[16], const uint8_t data_key[16]) {
  uint8_t key[32];
  memcpy(key, data_key, 16); /* mbedtls takes key1 (data) || key2 (tweak) */
  memcpy(key + 16, tweak_key, 16);
  mbedtls_aes_xts_init(&x->enc);
  mbedtls_aes_xts_init(&x->dec);
  int ok = !mbedtls_aes_xts_setkey_enc(&x->enc, key, 256) && !mbedtls_aes_xts_setkey_dec(&x->dec, key, 256);
  memset(key, 0, sizeof(key));
  if (!ok)
    err("AES-XTS key setup failed");
  return ok;
}

void xts_free(xts_t *x) {
  mbedtls_aes_xts_free(&x->enc);
  mbedtls_aes_xts_free(&x->dec);
}

int xts_sector(xts_t *x, int encrypt, uint64_t sector, uint8_t *buf, size_t len) {
  uint8_t unit[16] = {0}; /* data unit = sector number, little endian */
  wr64(unit, sector);
  if (mbedtls_aes_crypt_xts(encrypt ? &x->enc : &x->dec, encrypt ? MBEDTLS_AES_ENCRYPT : MBEDTLS_AES_DECRYPT, len,
                            unit, buf, buf)) {
    err("AES-XTS failed");
    return 0;
  }
  return 1;
}

/* --------------------------------------------------------------- CMAC ---- */

/* Multiply by x in GF(2^128), big endian (RFC 4493 subkey generation). */
static void cmac_double(uint8_t b[16]) {
  uint8_t carry = b[0] >> 7;
  for (int i = 0; i < 15; ++i)
    b[i] = (uint8_t)((b[i] << 1) | (b[i + 1] >> 7));
  b[15] = (uint8_t)(b[15] << 1);
  if (carry)
    b[15] ^= 0x87;
}

int aes_cmac(const uint8_t *key, size_t key_len, const void *data, size_t len, uint8_t out[16]) {
  const uint8_t *m = data;
  mbedtls_aes_context ctx;
  uint8_t k1[16] = {0}, k2[16], x[16] = {0}, last[16];
  int ok = 0;

  mbedtls_aes_init(&ctx);
  if (mbedtls_aes_setkey_enc(&ctx, key, (unsigned)key_len * 8) || mbedtls_aes_crypt_ecb(&ctx, MBEDTLS_AES_ENCRYPT, k1, k1))
    goto done;
  cmac_double(k1); /* K1 = L * x */
  memcpy(k2, k1, 16);
  cmac_double(k2); /* K2 = L * x^2 */

  size_t blocks = len ? (len + 15) / 16 : 1;
  int complete = len && len % 16 == 0;
  for (size_t b = 0; b + 1 < blocks; ++b) {
    for (int i = 0; i < 16; ++i)
      x[i] ^= m[b * 16 + i];
    if (mbedtls_aes_crypt_ecb(&ctx, MBEDTLS_AES_ENCRYPT, x, x))
      goto done;
  }
  size_t rest = len - (blocks - 1) * 16;
  memset(last, 0, 16);
  memcpy(last, m + (blocks - 1) * 16, rest);
  if (!complete)
    last[rest] = 0x80;
  for (int i = 0; i < 16; ++i)
    x[i] ^= last[i] ^ (complete ? k1[i] : k2[i]);
  if (mbedtls_aes_crypt_ecb(&ctx, MBEDTLS_AES_ENCRYPT, x, out))
    goto done;
  ok = 1;

done:
  if (!ok)
    err("AES-CMAC failed");
  mbedtls_aes_free(&ctx);
  return ok;
}

/* --------------------------------------------------------------- HMAC ---- */

int hmac_key_load(hmac_key_t *k, const uint8_t *key, size_t key_len) {
  if (key_len > sizeof(k->key))
    return 0;
  memcpy(k->key, key, key_len);
  k->len = key_len;
  return 1;
}

void hmac_key_free(hmac_key_t *k) { memset(k, 0, sizeof(*k)); }

int hmac_sha256_k(const hmac_key_t *k, const void *data, size_t len, uint8_t out[32]) {
  return hmac_sha256(k->key, k->len, data, len, out);
}

int hmac_sha256(const uint8_t *key, size_t key_len, const void *data, size_t len, uint8_t out[32]) {
  const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  if (!md || mbedtls_md_hmac(md, key, key_len, (const unsigned char *)data, len, out)) {
    err("HMAC-SHA256 failed");
    return 0;
  }
  return 1;
}
