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
#include "sealedkey.h"

#include <string.h>

#include "crypto.h"
#include "util.h"

int sealedkey_unseal(const keyset_t *ks, const uint8_t *data, size_t size, uint8_t mkey[32], int *revision) {
  uint8_t hash[32];

  if (size != SEALED_KEY_SIZE) {
    err("sealed key must be %d bytes (got %zu)", SEALED_KEY_SIZE, size);
    return 0;
  }
  if (memcmp(data, "pfsSKKey", 8) != 0) {
    err("sealed key has no pfsSKKey magic");
    return 0;
  }
  int rev = rd16(data + 8);
  if (revision)
    *revision = rev;
  if (rev < 1 || rev > SEALED_KEY_REVISIONS) {
    err("unsupported sealed key revision %d", rev);
    return 0;
  }
  if (!(ks->have_sealed_sign & (1u << (rev - 1))) || !(ks->have_sealed_enc & (1u << (rev - 1)))) {
    err("keys for sealed key revision %d are missing", rev);
    return 0;
  }
  if (!hmac_sha256(ks->sealed_sign[rev - 1], 16, data, 0x40, hash))
    return 0;
  if (memcmp(hash, data + 0x40, 32) != 0) {
    err("sealed key signature is invalid (revision %d)", rev);
    return 0;
  }
  return aes_cbc_cts(ks->sealed_enc[rev - 1], 16, 0, data + 0x10, data + 0x20, mkey, 32);
}

int sealedkey_rev_for_key_ver(int key_ver) { return key_ver <= 1 ? 1 : key_ver + 1; }

int sealedkey_create(const keyset_t *ks, int rev, uint8_t mkey[32], uint8_t out[SEALED_KEY_SIZE]) {
  if (rev < 1 || rev > SEALED_KEY_REVISIONS) {
    err("unsupported sealed key revision %d", rev);
    return 0;
  }
  if (!(ks->have_sealed_sign & (1u << (rev - 1))) || !(ks->have_sealed_enc & (1u << (rev - 1)))) {
    err("keys for sealed key revision %d are missing", rev);
    return 0;
  }
  memset(out, 0, SEALED_KEY_SIZE);
  memcpy(out, "pfsSKKey", 8);
  out[8] = (uint8_t)rev;
  if (!crypto_random(mkey, 32) || !crypto_random(out + 0x10, 16))
    return 0;
  if (!aes_cbc_cts(ks->sealed_enc[rev - 1], 16, 1, out + 0x10, mkey, out + 0x20, 32))
    return 0;
  return hmac_sha256(ks->sealed_sign[rev - 1], 16, out, 0x40, out + 0x40);
}
