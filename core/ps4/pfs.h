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
#ifndef SDTOOL_PFS_H
#define SDTOOL_PFS_H

#include <stddef.h>
#include <stdint.h>

#include "crypto.h"
#include "keys.h"

#define PFS_HEADER_SIZE 0x5A0
#define PFS_MAGIC 0x1332A0BULL

typedef struct {
  uint8_t *img; /* plaintext working copy of the whole image */
  size_t size;
  uint8_t orig_header[PFS_HEADER_SIZE];

  uint32_t bs;
  uint64_t nblocks;
  uint16_t mode;
  int format; /* mode & 3: 0=32, 1=32 signed, 2=64, 3=64 signed */
  int is_signed, is_encrypted, wide;
  uint32_t sd_key_ver;
  int sealed_rev;

  int has_backup;
  uint64_t backup_blk;

  uint8_t image_key[32], enc_key[32], sig_key[32];
  xts_t xts;
  hmac_key_t hk;

  size_t dinode_size;
  uint32_t inodes_per_block;
  size_t ent_size; /* block pointer entry size inside indirect blocks */

  uint64_t *itab; /* inode table blocks */
  size_t itab_n;
  uint32_t super_root_ino;
  uint32_t uroot_ino;

  const keyset_t *ks;

  /* set by pfs_create_empty() */
  int creating;
  uint8_t new_info[0x1E0]; /* plaintext header info data for a new container */
  uint64_t sfo_blocks;     /* if set, SAVEDATA_BLOCKS written into sce_sys/param.sfo */

  /* apollo-patcher: one bit per block of img that is still ciphertext (pfs_open_ex with lazy) */
  uint8_t *lazy;
} pfs_t;

int pfs_open(pfs_t *p, const uint8_t *image, size_t size, const uint8_t mkey[32], int sealed_rev, const keyset_t *ks);

/*
 * apollo-patcher: pfs_open, optionally LAZY -- blocks are decrypted the first
 * time something reads them rather than all at once. Reading one small file
 * out of a large container then costs a handful of blocks, which is what lets
 * a folder scan name an encrypted save without decrypting every one in full.
 * pfs_build() and pfs_verify() decrypt whatever is left before they start.
 */
int pfs_open_ex(pfs_t *p, const uint8_t *image, size_t size, const uint8_t mkey[32], int sealed_rev,
                const keyset_t *ks, int lazy);
/* Decrypts every block a lazy open has not touched yet. */
int pfs_materialize(pfs_t *p);

/*
 * apollo-patcher: the user files as buffers, by path relative to the user root
 * ("sce_sys/param.sfo", "SAVEDATA/memory.dat"), for a caller that has no
 * directory to extract into.
 *
 * pfs_list_files calls fn for every regular file, depth first, in each
 * directory's own order; fn returns 0 to stop. pfs_read_file hands back a
 * malloc'd copy. pfs_write_file replaces an EXISTING file's contents, taking
 * blocks from or returning them to the free space as the size needs, exactly
 * as pfs_repack does for a changed file; follow it with pfs_build.
 * Each returns 1 on success, and 0 (with the reason logged) otherwise.
 */
typedef int (*pfs_file_fn)(void *ctx, const char *path, uint64_t size, uint32_t flags);
int pfs_list_files(pfs_t *p, pfs_file_fn fn, void *ctx);
int pfs_read_file(pfs_t *p, const char *path, uint8_t **data, size_t *size);
int pfs_write_file(pfs_t *p, const char *path, const uint8_t *data, size_t size);
#define PFS_FILE_COMPRESSED 0x1 /* flags: PFSC-compressed, which pfs_write_file refuses */
void pfs_close(pfs_t *p);

/*
 * Builds an empty container the way the console lays one out: header, inode
 * table, bitmaps, block address table (key version >= 2), super-root and
 * user root directories. Fill it with pfs_repack(), then pfs_build().
 */
int pfs_create_empty(pfs_t *p, const keyset_t *ks, int key_ver, int sealed_rev, uint64_t nblocks, const uint8_t mkey[32]);

/* Decrypted header info data (needs HDR_DATA_KEY). */
int pfs_get_info(pfs_t *p, uint8_t out[0x1E0]);

/*
 * Open PSID: compare it with the digest in the header info data, or write the
 * digest for it (for "encrypt" and "create"). Need open_psid_sig_key and
 * sd_hdr_data_key; key versions <= 2 have no digest.
 */
int pfs_check_open_psid(pfs_t *p, const uint8_t psid[16], int *match);
int pfs_set_open_psid(pfs_t *p, const uint8_t psid[16]);

/* param.sfo helpers for 8-byte integer-like values such as SAVEDATA_BLOCKS. */
int sfo_get_u64(const uint8_t *sfo, size_t size, const char *key, uint64_t *value);
int sfo_set_u64(uint8_t *sfo, size_t size, const char *key, uint64_t value);

void pfs_print_info(pfs_t *p);
/*
 * Returns the number of problems found, or -1 on error. Departures from the
 * console's own layout (block address table values, a stale backup header)
 * are warnings, and only count as problems when strict is set.
 */
int pfs_verify(pfs_t *p, int strict);
int pfs_extract(pfs_t *p, const char *out_dir);
typedef struct {
  int delete_missing; /* remove image files that are not in in_dir */
} pfs_repack_opts_t;

typedef struct {
  unsigned updated, unchanged, added, removed;
} pfs_repack_stats_t;

/*
 * Makes the image's user files match in_dir: rewrites changed files
 * (reallocating blocks when the size needs it), adds new files and
 * directories and, with delete_missing, removes the ones not in in_dir.
 * Returns 1 on success.
 */
int pfs_repack(pfs_t *p, const char *in_dir, const pfs_repack_opts_t *opts, pfs_repack_stats_t *st);
/*
 * Re-signs the tree, refreshes header_hash / auth code / bottom signature /
 * backup header and returns the encrypted image (caller frees *out).
 * copy_ctr < 0 keeps the auth code's copy counter.
 */
int pfs_build(pfs_t *p, int64_t copy_ctr, uint8_t **out, size_t *out_size);

#endif
