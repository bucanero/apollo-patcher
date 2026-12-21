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
 * PFS (PS4 save data) image handling.
 *
 * Layout notes (cross-checked against pkg_pfs_tool, save-tool, ps4save-rs and
 * real saves):
 *   - Block 0 holds the 0x5A0-byte header and, for sd_key_ver >= 2, the auth
 *     code at 0x7F90. It is never encrypted.
 *   - One block holds a plaintext backup header (nbackup = 1); its position
 *     depends on the block count. It is never encrypted either.
 *   - All other blocks are AES-128-XTS encrypted in 0x1000-byte sectors whose
 *     number is the absolute byte offset >> 12.
 *   - Signed formats store HMAC-SHA256(sig_key, full plaintext block) next to
 *     every block pointer: in dinodes, in indirect blocks and, for the inode
 *     table, in the header's super-root dinode (always the 64-bit signed
 *     layout).
 */
#include "pfs.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "util.h"

#define SECTOR_SIZE 0x1000

#define HDR_VERSION 0x000
#define HDR_MAGIC 0x008
#define HDR_MODE 0x01C
#define HDR_BLOCK_SIZE 0x020
#define HDR_NBACKUP 0x024
#define HDR_NBLOCK 0x028
#define HDR_DINODE_COUNT 0x030
#define HDR_DATA_BLOCK_COUNT 0x038
#define HDR_DINODE_BLOCK_COUNT 0x040
#define HDR_SUPER_ROOT_INO 0x048
#define HDR_SUPER_ROOT_DINODE 0x050
#define HDR_SD_KEY_VER 0x36C
#define HDR_CRYPT_SEED 0x370
#define HDR_HEADER_HASH 0x380
#define HDR_INFO_DATA 0x3A0
#define HDR_INFO_DATA_SIZE 0x1E0
#define HDR_BOTTOM_SIG 0x580
#define HDR_HASH_COVER 0x380

#define AUTH_OFFSET 0x7F90
#define AUTH_IV (AUTH_OFFSET + 0x10)
#define AUTH_DATA (AUTH_OFFSET + 0x20)
#define AUTH_DATA_SIZE 0x50
static const uint8_t AUTH_MAGIC[8] = {0x79, 0x2B, 0x1A, 0xC1, 0xBB, 0x9B, 0x9A, 0x45};

#define DI_MODE 0x00
#define DI_FLAGS 0x04
#define DI_SIZE 0x08
#define DI_SIZE_UNCOMPRESSED 0x10
#define DI_UNION 0x60

#define FILE_TYPE_MASK 0170000
#define FILE_TYPE_DIR 0040000
#define FILE_TYPE_REG 0100000
#define FILE_FLAG_COMPRESSED 0x1

#define DIRENT_FILE 2
#define DIRENT_DIR 3
#define DIRENT_THIS 4
#define DIRENT_PARENT 5

#define DIRECT_BLOCKS 12

/* ------------------------------------------------------------ helpers ---- */

typedef struct {
  uint64_t blk;
  uint8_t *entry;  /* points at the digest (signed formats) */
  int level;       /* 0 = data block, 1 = indirect block, 2 = double indirect */
  uint64_t parent; /* indirect block holding the pointer, 0 if it is in the dinode */
} bref_t;

typedef struct {
  bref_t *v;
  size_t n, cap;
} brefs_t;

static int brefs_push_from(brefs_t *r, uint64_t blk, uint8_t *entry, int level, uint64_t parent) {
  if (r->n == r->cap) {
    size_t cap = r->cap ? r->cap * 2 : 64;
    bref_t *v = realloc(r->v, cap * sizeof(*v));
    if (!v)
      return 0;
    r->v = v;
    r->cap = cap;
  }
  r->v[r->n++] = (bref_t){blk, entry, level, parent};
  return 1;
}

static int brefs_push(brefs_t *r, uint64_t blk, uint8_t *entry, int level) {
  return brefs_push_from(r, blk, entry, level, 0);
}

static void brefs_free(brefs_t *r) {
  free(r->v);
  memset(r, 0, sizeof(*r));
}

typedef struct {
  uint32_t ino;
  uint32_t type;
  char name[256];
} dent_t;

typedef struct {
  dent_t *v;
  size_t n, cap;
} dents_t;

static void dents_free(dents_t *d) {
  free(d->v);
  memset(d, 0, sizeof(*d));
}

/*
 * apollo-patcher: every block access goes through here, so this is the one
 * place a lazy open (pfs_open_ex) has to decrypt on first touch. The blocks
 * outside it -- block 0 and the backup header -- are plaintext on disk.
 */
static void lazy_decrypt(pfs_t *p, uint64_t blk) {
  p->lazy[blk / 8] &= (uint8_t)~(1u << (blk % 8));
  uint8_t *b = p->img + blk * p->bs;
  for (uint32_t off = 0; off < p->bs; off += SECTOR_SIZE)
    xts_sector(&p->xts, 0, (blk * p->bs + off) / SECTOR_SIZE, b + off, SECTOR_SIZE);
}

static uint8_t *blk_ptr(pfs_t *p, uint64_t blk) {
  if (p->lazy && blk < p->nblocks && ((p->lazy[blk / 8] >> (blk % 8)) & 1))
    lazy_decrypt(p, blk);
  return p->img + blk * p->bs;
}

static uint64_t backup_block_for(uint64_t nblocks, uint32_t bs) {
  /* ps4save-rs calculate_backup_header_offset(); verified on real saves. */
  uint64_t base, origin;
  if (nblocks < 96 || nblocks > 32768)
    return 0;
  if (nblocks < 10000) {
    base = 0x1F8000;
    origin = 95;
  } else if (nblocks < 20001) {
    base = 0x9CC0000;
    origin = 10000;
  } else if (nblocks < 30000) {
    base = 0x13908000;
    origin = 20001;
  } else {
    base = 0x1D548000;
    origin = 30000;
  }
  uint64_t off = base + (nblocks - origin) / 2 * bs;
  return off % bs ? 0 : off / bs;
}

static int is_plain_block(const pfs_t *p, uint64_t blk) { return blk == 0 || (p->has_backup && blk == p->backup_blk); }

static int crypt_blocks(pfs_t *p, uint8_t *img, int encrypt) {
  if (!p->is_encrypted)
    return 1;
  for (uint64_t b = 1; b < p->nblocks; ++b) {
    if (is_plain_block(p, b))
      continue;
    uint8_t *blk = img + b * p->bs;
    for (uint32_t off = 0; off < p->bs; off += SECTOR_SIZE) {
      uint64_t sector = (b * p->bs + off) / SECTOR_SIZE;
      if (!xts_sector(&p->xts, encrypt, sector, blk + off, SECTOR_SIZE))
        return 0;
    }
  }
  return 1;
}

/* --------------------------------------------------- block pointer trees -- */

static uint64_t entry_blk(const uint8_t *e, int wide) { return wide ? rd64(e + 32) : rd32(e + 32); }

static int check_blk(pfs_t *p, uint64_t blk, const char *what) {
  if (blk == 0 || blk >= p->nblocks || is_plain_block(p, blk)) {
    err("invalid block number %llu in %s", (unsigned long long)blk, what);
    return 0;
  }
  return 1;
}

static int collect_indirect(pfs_t *p, uint64_t iblk, uint64_t n, uint64_t *got, brefs_t *out) {
  uint8_t *base = blk_ptr(p, iblk);
  size_t per = p->bs / p->ent_size;
  for (size_t k = 0; k < per && *got < n; ++k) {
    uint8_t *e = base + k * p->ent_size;
    uint64_t b = entry_blk(e, p->wide);
    if (!check_blk(p, b, "indirect block") || !brefs_push_from(out, b, e, 0, iblk))
      return 0;
    ++*got;
  }
  return 1;
}

/*
 * Collects every block reference of a dinode: n data blocks plus the indirect
 * blocks that point at them. hdr_layout selects the header's super-root
 * dinode, which always uses the 64-bit signed layout.
 */
static int collect_blocks(pfs_t *p, uint8_t *d, int hdr_layout, brefs_t *out) {
  int dwide = hdr_layout ? 1 : p->wide;
  size_t des = 32 + (dwide ? 8 : 4);
  uint64_t n = dwide ? rd64(d + DI_UNION) : rd32(d + DI_UNION);
  uint8_t *ents = d + DI_UNION + (dwide ? 8 : 4);
  uint64_t got = 0;

  for (int i = 0; i < DIRECT_BLOCKS && got < n; ++i) {
    uint8_t *e = ents + i * des;
    uint64_t b = entry_blk(e, dwide);
    if (!check_blk(p, b, "direct block") || !brefs_push(out, b, e, 0))
      return 0;
    ++got;
  }
  if (got < n) {
    uint8_t *e = ents + DIRECT_BLOCKS * des;
    uint64_t ib = entry_blk(e, dwide);
    if (!check_blk(p, ib, "indirect pointer") || !brefs_push(out, ib, e, 1))
      return 0;
    if (!collect_indirect(p, ib, n, &got, out))
      return 0;
  }
  if (got < n) {
    uint8_t *e = ents + (DIRECT_BLOCKS + 1) * des;
    uint64_t dib = entry_blk(e, dwide);
    if (!check_blk(p, dib, "double indirect pointer") || !brefs_push(out, dib, e, 2))
      return 0;
    uint8_t *base = blk_ptr(p, dib);
    size_t per = p->bs / p->ent_size;
    for (size_t k = 0; k < per && got < n; ++k) {
      uint8_t *ie = base + k * p->ent_size;
      uint64_t ib = entry_blk(ie, p->wide);
      if (!check_blk(p, ib, "indirect block") || !brefs_push_from(out, ib, ie, 1, dib))
        return 0;
      if (!collect_indirect(p, ib, n, &got, out))
        return 0;
    }
  }
  if (got < n) {
    err("file needs triple indirect blocks, which are not supported");
    return 0;
  }
  return 1;
}

/* ------------------------------------------------------ inodes and dirs -- */

static uint8_t *get_dinode(pfs_t *p, uint32_t ino) {
  uint64_t idx = ino / p->inodes_per_block;
  if (idx >= p->itab_n)
    return NULL;
  return blk_ptr(p, p->itab[idx]) + (ino % p->inodes_per_block) * p->dinode_size;
}

static int is_dir(const uint8_t *d) { return (rd16(d + DI_MODE) & FILE_TYPE_MASK) == FILE_TYPE_DIR; }
static int is_reg(const uint8_t *d) { return (rd16(d + DI_MODE) & FILE_TYPE_MASK) == FILE_TYPE_REG; }

static int dir_list(pfs_t *p, uint32_t ino, dents_t *out) {
  uint8_t *d = get_dinode(p, ino);
  brefs_t refs = {0};
  int ok = 0;

  memset(out, 0, sizeof(*out));
  if (!d || !is_dir(d)) {
    err("inode %u is not a directory", ino);
    return 0;
  }
  if (!collect_blocks(p, d, 0, &refs))
    goto done;

  uint64_t remaining = rd64(d + DI_SIZE);
  for (size_t i = 0; i < refs.n && remaining; ++i) {
    if (refs.v[i].level != 0)
      continue;
    const uint8_t *b = blk_ptr(p, refs.v[i].blk);
    size_t lim = remaining < p->bs ? (size_t)remaining : p->bs;
    size_t o = 0;
    while (o + 16 <= lim) {
      uint32_t eino = rd32(b + o), type = rd32(b + o + 4), ns = rd32(b + o + 8), es = rd32(b + o + 12);
      if (es == 0)
        break;
      if (es < 16 || o + es > p->bs || ns > es - 16 || ns >= sizeof(out->v[0].name)) {
        err("corrupt directory entry in inode %u", ino);
        goto done;
      }
      if (out->n == out->cap) {
        size_t cap = out->cap ? out->cap * 2 : 16;
        dent_t *v = realloc(out->v, cap * sizeof(*v));
        if (!v)
          goto done;
        out->v = v;
        out->cap = cap;
      }
      dent_t *de = &out->v[out->n++];
      de->ino = eino;
      de->type = type;
      memcpy(de->name, b + o + 16, ns);
      de->name[ns] = '\0';
      o += es;
    }
    remaining -= lim;
  }
  ok = 1;

done:
  brefs_free(&refs);
  if (!ok)
    dents_free(out);
  return ok;
}

static int is_dot(const dent_t *e) {
  return e->type == DIRENT_THIS || e->type == DIRENT_PARENT || !strcmp(e->name, ".") || !strcmp(e->name, "..");
}

/* Calls fn for every inode reachable from the super-root directory. */
typedef int (*visit_fn)(pfs_t *p, uint32_t ino, uint8_t *d, void *ctx);

static int walk(pfs_t *p, uint32_t ino, uint8_t *seen, visit_fn fn, void *ctx, int depth) {
  uint64_t max = (uint64_t)p->itab_n * p->inodes_per_block;
  if (ino >= max) {
    err("inode %u out of range", ino);
    return 0;
  }
  if (seen[ino / 8] & (1 << (ino % 8)))
    return 1;
  seen[ino / 8] |= (uint8_t)(1 << (ino % 8));
  if (depth > 64) {
    err("directory tree too deep");
    return 0;
  }
  uint8_t *d = get_dinode(p, ino);
  if (!fn(p, ino, d, ctx))
    return 0;
  if (!is_dir(d))
    return 1;

  dents_t ents;
  if (!dir_list(p, ino, &ents))
    return 0;
  int ok = 1;
  for (size_t i = 0; i < ents.n && ok; ++i)
    if (!is_dot(&ents.v[i]))
      ok = walk(p, ents.v[i].ino, seen, fn, ctx, depth + 1);
  dents_free(&ents);
  return ok;
}

static int walk_all(pfs_t *p, visit_fn fn, void *ctx) {
  uint64_t max = (uint64_t)p->itab_n * p->inodes_per_block;
  uint8_t *seen = calloc((size_t)(max + 7) / 8, 1);
  if (!seen)
    return 0;
  int ok = walk(p, p->super_root_ino, seen, fn, ctx, 0);
  free(seen);
  return ok;
}

/* ------------------------------------------------------------- opening -- */

/* mkey -> image key -> XTS and signing keys. */
static int derive_keys(pfs_t *p, const uint8_t mkey[32], const uint8_t seed[16]) {
  const keyset_t *ks = p->ks;
  uint8_t buf[4 + 16];
  if (!(ks->have_content & (1u << (p->sd_key_ver - 1)))) {
    err("sd_content_key_%u is missing from the key file", p->sd_key_ver);
    return 0;
  }
  if (!aes_cbc_cts(ks->content[p->sd_key_ver - 1], 16, 0, ks->content_iv, mkey, p->image_key, 32))
    return 0;
  wr32(buf, 1);
  memcpy(buf + 4, seed, 16);
  if (!hmac_sha256(p->image_key, 32, buf, sizeof(buf), p->enc_key))
    return 0;
  wr32(buf, 2);
  if (!hmac_sha256(p->image_key, 32, buf, sizeof(buf), p->sig_key))
    return 0;
  if (!xts_init(&p->xts, p->enc_key, p->enc_key + 16))
    return 0;
  return hmac_key_load(&p->hk, p->sig_key, 32);
}

int pfs_open(pfs_t *p, const uint8_t *image, size_t size, const uint8_t mkey[32], int sealed_rev, const keyset_t *ks) {
  return pfs_open_ex(p, image, size, mkey, sealed_rev, ks, 0);
}

int pfs_materialize(pfs_t *p) {
  if (!p->lazy)
    return 1;
  for (uint64_t b = 0; b < p->nblocks; ++b)
    blk_ptr(p, b);
  free(p->lazy);
  p->lazy = NULL;
  return 1;
}

int pfs_open_ex(pfs_t *p, const uint8_t *image, size_t size, const uint8_t mkey[32], int sealed_rev,
                const keyset_t *ks, int lazy) {
  static const size_t dinode_union_sizes[4] = {0x48, 0x268, 0x90, 0x2B0};

  memset(p, 0, sizeof(*p));
  p->ks = ks;
  p->sealed_rev = sealed_rev;

  if (size < 0x8000) {
    err("image is too small (%zu bytes)", size);
    return 0;
  }
  if (rd64(image + HDR_MAGIC) != PFS_MAGIC) {
    err("not a PFS image (bad magic)");
    return 0;
  }
  if (rd64(image + HDR_VERSION) != 1)
    warn("unexpected PFS version %llu", (unsigned long long)rd64(image + HDR_VERSION));

  p->bs = rd32(image + HDR_BLOCK_SIZE);
  if (p->bs < 0x1000 || p->bs > 0x200000 || (p->bs & (p->bs - 1)) || size % p->bs) {
    err("unsupported block size 0x%x for a %zu byte image", p->bs, size);
    return 0;
  }
  p->nblocks = size / p->bs;
  p->mode = rd16(image + HDR_MODE);
  p->format = p->mode & 3;
  p->is_signed = p->mode & 1;
  p->wide = (p->mode & 2) != 0;
  p->is_encrypted = (p->mode & 4) != 0;
  if (!p->is_signed) {
    err("unsigned PFS images are not supported (mode 0x%x)", p->mode);
    return 0;
  }
  p->dinode_size = 0x60 + dinode_union_sizes[p->format];
  p->inodes_per_block = p->bs / (uint32_t)p->dinode_size;
  p->ent_size = 32 + (p->wide ? 8 : 4);
  p->super_root_ino = (uint32_t)rd64(image + HDR_SUPER_ROOT_INO);

  p->sd_key_ver = rd32(image + HDR_SD_KEY_VER);
  if (p->sd_key_ver < 1 || p->sd_key_ver > CONTENT_KEY_VERSIONS) {
    err("unsupported sd_key_ver %u", p->sd_key_ver);
    return 0;
  }
  if (!derive_keys(p, mkey, image + HDR_CRYPT_SEED))
    return 0;

  p->img = malloc(size);
  if (!p->img) {
    err("out of memory");
    return 0;
  }
  memcpy(p->img, image, size);
  p->size = size;
  memcpy(p->orig_header, image, PFS_HEADER_SIZE);

  uint64_t bb = backup_block_for(p->nblocks, p->bs);
  if (rd32(image + HDR_NBACKUP) && bb && bb < p->nblocks && rd64(image + bb * p->bs + HDR_MAGIC) == PFS_MAGIC) {
    p->has_backup = 1;
    p->backup_blk = bb;
  } else if (rd32(image + HDR_NBACKUP)) {
    warn("header says there is a backup header, but it was not found");
  }

  /* Check the header hash before trusting anything decrypted with these keys. */
  uint8_t cover[PFS_HEADER_SIZE] = {0}, hash[32];
  memcpy(cover, p->img, HDR_HASH_COVER);
  if (!hmac_sha256_k(&p->hk, cover, sizeof(cover), hash))
    return 0;
  if (memcmp(hash, p->img + HDR_HEADER_HASH, 32) != 0) {
    err("header hash does not match: wrong content key for sd_key_ver %u, or a damaged image", p->sd_key_ver);
    return 0;
  }

  if (lazy && p->is_encrypted) {
    p->lazy = calloc((size_t)(p->nblocks + 7) / 8, 1);
    if (!p->lazy) {
      err("out of memory");
      return 0;
    }
    for (uint64_t b = 1; b < p->nblocks; ++b)
      if (!is_plain_block(p, b))
        p->lazy[b / 8] |= (uint8_t)(1u << (b % 8));
  } else if (!crypt_blocks(p, p->img, 0)) {
    return 0;
  }

  /* Inode table = data blocks of the header's super-root dinode. */
  brefs_t refs = {0};
  if (!collect_blocks(p, p->img + HDR_SUPER_ROOT_DINODE, 1, &refs)) {
    brefs_free(&refs);
    return 0;
  }
  p->itab = malloc(refs.n * sizeof(*p->itab));
  if (!p->itab) {
    brefs_free(&refs);
    return 0;
  }
  for (size_t i = 0; i < refs.n; ++i)
    if (refs.v[i].level == 0)
      p->itab[p->itab_n++] = refs.v[i].blk;
  brefs_free(&refs);

  /* Find the user root ("uroot") in the super-root directory. */
  dents_t ents;
  if (!dir_list(p, p->super_root_ino, &ents))
    return 0;
  p->uroot_ino = 1;
  for (size_t i = 0; i < ents.n; ++i)
    if (!strcmp(ents.v[i].name, "uroot"))
      p->uroot_ino = ents.v[i].ino;
  dents_free(&ents);
  return 1;
}

void pfs_close(pfs_t *p) {
  xts_free(&p->xts);
  hmac_key_free(&p->hk);
  free(p->img);
  free(p->itab);
  free(p->lazy);
  memset(p, 0, sizeof(*p));
}


/* ------------------------------------------------------------- create --- */

#define NEW_INODE_COUNT 1024
#define FLAGS_SYSTEM 0x1001E

static void raw_bit_set(uint8_t *bm, uint64_t bit) { bm[bit / 8] |= (uint8_t)(0x80 >> (bit % 8)); }

static void put_dirent(uint8_t *blk, size_t *off, uint32_t ino, uint32_t type, const char *name) {
  size_t ns = strlen(name);
  uint32_t es = (uint32_t)((16 + ns + 1 + 7) & ~(size_t)7);
  wr32(blk + *off, ino);
  wr32(blk + *off + 4, type);
  wr32(blk + *off + 8, (uint32_t)ns);
  wr32(blk + *off + 12, es);
  memcpy(blk + *off + 16, name, ns);
  *off += es;
}

/* A system inode whose data is n consecutive blocks starting at blk (n <= 12). */
static void put_inode(pfs_t *p, uint32_t ino, uint16_t mode, uint16_t link, uint32_t flags, uint64_t size,
                      uint64_t size_unc, uint64_t t, uint64_t blk, uint32_t n) {
  uint8_t *d = get_dinode(p, ino);
  memset(d, 0, p->dinode_size);
  d[0] = (uint8_t)mode;
  d[1] = (uint8_t)(mode >> 8);
  d[2] = (uint8_t)link;
  d[3] = (uint8_t)(link >> 8);
  wr32(d + DI_FLAGS, flags);
  wr64(d + DI_SIZE, size);
  wr64(d + DI_SIZE_UNCOMPRESSED, size_unc);
  for (int i = 0; i < 4; ++i)
    wr64(d + 0x18 + i * 8, t);
  wr32(d + DI_UNION, n);
  for (uint32_t i = 0; i < n; ++i) /* direct entries; digests are filled in when signing */
    wr32(d + DI_UNION + 4 + i * 36 + 32, (uint32_t)(blk + i));
}

static uint32_t blocks_for(uint64_t size, uint32_t bs) { return (uint32_t)((size + bs - 1) / bs); }

int pfs_create_empty(pfs_t *p, const keyset_t *ks, int key_ver, int sealed_rev, uint64_t nblocks, const uint8_t mkey[32]) {
  uint8_t seed[16];
  uint64_t now = (uint64_t)time(NULL);

  memset(p, 0, sizeof(*p));
  p->ks = ks;
  p->creating = 1;
  p->sealed_rev = sealed_rev;
  p->bs = 0x8000;
  p->nblocks = nblocks;
  p->mode = 0xD; /* signed, 32-bit, encrypted (+ the always-set 0x8) */
  p->format = 1;
  p->is_signed = 1;
  p->is_encrypted = 1;
  p->wide = 0;
  p->dinode_size = 0x60 + 0x268;
  p->inodes_per_block = p->bs / (uint32_t)p->dinode_size;
  p->ent_size = 36;
  p->sd_key_ver = (uint32_t)key_ver;
  p->super_root_ino = 0;
  p->uroot_ino = 1;

  if (key_ver < 1 || key_ver > CONTENT_KEY_VERSIONS) {
    err("unsupported key version %d", key_ver);
    return 0;
  }
  p->backup_blk = backup_block_for(nblocks, p->bs);
  if (!p->backup_blk || p->backup_blk >= nblocks) {
    err("a container needs 96 to 32768 blocks (got %llu)", (unsigned long long)nblocks);
    return 0;
  }
  p->has_backup = 1;

  if (!crypto_random(seed, sizeof(seed)) || !derive_keys(p, mkey, seed))
    return 0;

  p->size = nblocks * p->bs;
  p->img = calloc(1, p->size);
  if (!p->img) {
    err("out of memory");
    return 0;
  }

  /* Inode table: 1024 inodes in 23 blocks, 2..13 direct and 14..24 through indirect block 1. */
  uint64_t itab_blocks = (NEW_INODE_COUNT + p->inodes_per_block - 1) / p->inodes_per_block;
  p->itab_n = itab_blocks;
  p->itab = malloc(itab_blocks * sizeof(*p->itab));
  if (!p->itab)
    return 0;
  for (uint64_t i = 0; i < itab_blocks; ++i)
    p->itab[i] = 2 + i;

  uint8_t *h = p->img;
  wr64(h + HDR_VERSION, 1);
  wr64(h + HDR_MAGIC, PFS_MAGIC);
  h[HDR_MODE] = (uint8_t)p->mode;
  wr32(h + HDR_BLOCK_SIZE, p->bs);
  wr32(h + HDR_NBACKUP, 1);
  wr64(h + HDR_NBLOCK, 1);
  wr64(h + HDR_DINODE_COUNT, NEW_INODE_COUNT);
  wr64(h + HDR_DATA_BLOCK_COUNT, nblocks);
  wr64(h + HDR_DINODE_BLOCK_COUNT, itab_blocks);
  wr64(h + HDR_SUPER_ROOT_INO, 0);
  wr32(h + HDR_SD_KEY_VER, (uint32_t)key_ver);
  memcpy(h + HDR_CRYPT_SEED, seed, 16);

  uint8_t *sr = h + HDR_SUPER_ROOT_DINODE; /* always the 64-bit signed layout */
  sr[2] = 1;                                /* link count */
  wr32(sr + DI_FLAGS, FLAGS_SYSTEM);
  wr64(sr + DI_SIZE, (uint64_t)NEW_INODE_COUNT * p->dinode_size);
  wr64(sr + DI_UNION, itab_blocks);
  for (uint64_t i = 0; i < itab_blocks && i < DIRECT_BLOCKS; ++i)
    wr64(sr + DI_UNION + 8 + i * 40 + 32, p->itab[i]);
  if (itab_blocks > DIRECT_BLOCKS) {
    wr64(sr + DI_UNION + 8 + DIRECT_BLOCKS * 40 + 32, 1);
    for (uint64_t i = DIRECT_BLOCKS; i < itab_blocks; ++i)
      wr32(blk_ptr(p, 1) + (i - DIRECT_BLOCKS) * 36 + 32, (uint32_t)p->itab[i]);
  }

  /* System files and the two root directories, in the console's block order. */
  int has_bat = key_ver >= 2;
  uint64_t next = 2 + itab_blocks;
  /* Each system file takes as many consecutive blocks as it needs (the block
   * address table spans 2 blocks at 11718 blocks, as on the console). */
  uint64_t bm_size = (nblocks + 7) / 8, bat_size = nblocks * 4, ibm_size = NEW_INODE_COUNT / 8;
  uint32_t n_bm = blocks_for(bm_size, p->bs), n_ibm = blocks_for(ibm_size, p->bs);
  uint32_t n_bat = has_bat ? blocks_for(bat_size, p->bs) : 0;
  uint64_t b_blk_bm = next;
  next += n_bm;
  uint64_t b_badblk = next;
  next += n_bm;
  uint64_t b_ino_bm = next;
  next += n_ibm;
  uint64_t b_bat = has_bat ? next : 0;
  next += n_bat;
  uint64_t b_sroot = next++, b_uroot = next++;

  put_inode(p, 0, FILE_TYPE_DIR | 0777, 1, FLAGS_SYSTEM, p->bs, p->bs, now, b_sroot, 1);
  put_inode(p, 1, FILE_TYPE_DIR | 0777, 3, FLAGS_SYSTEM, p->bs, p->bs, 0, b_uroot, 1);
  put_inode(p, 2, FILE_TYPE_REG | 0777, 1, FLAGS_SYSTEM, bm_size, bm_size, now, b_blk_bm, n_bm);
  put_inode(p, 3, FILE_TYPE_REG | 0777, 1, FLAGS_SYSTEM, bm_size, bm_size, now, b_badblk, n_bm);
  put_inode(p, 4, FILE_TYPE_REG | 0777, 1, FLAGS_SYSTEM, ibm_size, ibm_size, now, b_ino_bm, n_ibm);
  if (has_bat)
    put_inode(p, 5, FILE_TYPE_REG | 0777, 1, FLAGS_SYSTEM, bat_size, bat_size, now, b_bat, n_bat);

  size_t off = 0;
  uint8_t *srd = blk_ptr(p, b_sroot);
  put_dirent(srd, &off, 1, DIRENT_DIR, "uroot");
  put_dirent(srd, &off, 2, DIRENT_FILE, "blk_bitmap");
  put_dirent(srd, &off, 3, DIRENT_FILE, "badblk_bitmap");
  put_dirent(srd, &off, 4, DIRENT_FILE, "ino_bitmap");
  if (has_bat)
    put_dirent(srd, &off, 5, DIRENT_FILE, "block_addr_table");
  off = 0;
  uint8_t *urd = blk_ptr(p, b_uroot);
  put_dirent(urd, &off, 1, DIRENT_THIS, ".");
  put_dirent(urd, &off, 1, DIRENT_PARENT, "..");

  /* Bitmaps: every block so far plus the backup header; system inodes. */
  uint8_t *bbm = blk_ptr(p, b_blk_bm), *ibm = blk_ptr(p, b_ino_bm);
  for (uint64_t b = 0; b < next; ++b)
    raw_bit_set(bbm, b);
  raw_bit_set(bbm, p->backup_blk);
  for (uint32_t i = 0; i <= (has_bat ? 5u : 4u); ++i)
    raw_bit_set(ibm, i);

  if (has_bat) {
    uint8_t *bat = blk_ptr(p, b_bat); /* consecutive blocks: one contiguous table */
    for (uint32_t i = 0; i < n_bm; ++i) {
      wr32(bat + (b_blk_bm + i) * 4, 2);
      wr32(bat + (b_badblk + i) * 4, 3);
    }
    for (uint32_t i = 0; i < n_ibm; ++i)
      wr32(bat + (b_ino_bm + i) * 4, 4);
    for (uint32_t i = 0; i < n_bat; ++i)
      wr32(bat + (b_bat + i) * 4, 5);
    wr32(bat + b_sroot * 4, 0);
    wr32(bat + b_uroot * 4, 1);
  }

  memcpy(p->orig_header, p->img, PFS_HEADER_SIZE);
  return 1;
}

int pfs_get_info(pfs_t *p, uint8_t out[0x1E0]) {
  if (!p->ks->have_hdr_data) {
    err("sd_hdr_data_key is needed to read the header info data");
    return 0;
  }
  return aes_cbc_cts(p->ks->hdr_data, 16, 0, p->ks->hdr_data_iv, p->img + HDR_INFO_DATA, out, HDR_INFO_DATA_SIZE);
}

/* ---------------------------------------------------------- Open PSID -- */

/*
 * The header info data holds open_psid_digest = AES-CMAC(open_psid_sig_key,
 * Open PSID) of the console that wrote the save (sd_key_ver > 2). Consoles
 * and the other tools treat a mismatch as a warning, not an error.
 */
#define INFO_OPEN_PSID_DIGEST 0x10

static int open_psid_digest(pfs_t *p, const uint8_t psid[16], uint8_t out[16]) {
  if (!p->ks->have_open_psid_sig) {
    err("open_psid_sig_key is needed for --open-psid");
    return 0;
  }
  return aes_cmac(p->ks->open_psid_sig, 16, psid, 16, out);
}

int pfs_check_open_psid(pfs_t *p, const uint8_t psid[16], int *match) {
  uint8_t info[HDR_INFO_DATA_SIZE], digest[16];
  if (p->sd_key_ver <= 2) {
    warn("key version %u saves have no Open PSID digest", p->sd_key_ver);
    return 0;
  }
  if (!pfs_get_info(p, info) || !open_psid_digest(p, psid, digest))
    return 0;
  *match = !memcmp(info + INFO_OPEN_PSID_DIGEST, digest, 16);
  return 1;
}

int pfs_set_open_psid(pfs_t *p, const uint8_t psid[16]) {
  uint8_t info[HDR_INFO_DATA_SIZE], digest[16];
  if (p->sd_key_ver <= 2) {
    warn("key version %u saves have no Open PSID digest; --open-psid is ignored", p->sd_key_ver);
    return 1;
  }
  if (!open_psid_digest(p, psid, digest))
    return 0;
  if (p->creating) { /* the info data is encrypted when the container is finished */
    memcpy(p->new_info + INFO_OPEN_PSID_DIGEST, digest, 16);
    return 1;
  }
  if (!pfs_get_info(p, info))
    return 0;
  memcpy(info + INFO_OPEN_PSID_DIGEST, digest, 16);
  return aes_cbc_cts(p->ks->hdr_data, 16, 1, p->ks->hdr_data_iv, info, p->img + HDR_INFO_DATA, HDR_INFO_DATA_SIZE);
}

/* ----------------------------------------------------------- param.sfo -- */

static uint8_t *sfo_find(uint8_t *sfo, size_t size, const char *key, uint32_t *len) {
  if (size < 20 || memcmp(sfo, "\0PSF", 4))
    return NULL;
  uint32_t kt = rd32(sfo + 8), dt = rd32(sfo + 12), n = rd32(sfo + 16);
  for (uint32_t i = 0; i < n; ++i) {
    size_t e = 20 + (size_t)i * 16;
    if (e + 16 > size)
      return NULL;
    uint32_t ko = rd16(sfo + e), l = rd32(sfo + e + 4), dofs = rd32(sfo + e + 12);
    size_t kp = (size_t)kt + ko;
    if (kp >= size || (size_t)dt + dofs + l > size)
      return NULL;
    if (!strncmp((const char *)sfo + kp, key, size - kp) && strlen(key) < size - kp) {
      *len = l;
      return sfo + dt + dofs;
    }
  }
  return NULL;
}

int sfo_get_u64(const uint8_t *sfo, size_t size, const char *key, uint64_t *value) {
  uint32_t len;
  uint8_t *v = sfo_find((uint8_t *)sfo, size, key, &len);
  if (!v || len < 8)
    return 0;
  *value = rd64(v);
  return 1;
}

int sfo_set_u64(uint8_t *sfo, size_t size, const char *key, uint64_t value) {
  uint32_t len;
  uint8_t *v = sfo_find(sfo, size, key, &len);
  if (!v || len < 8)
    return 0;
  wr64(v, value);
  return 1;
}

/* ---------------------------------------------------------- allocation -- */

/*
 * Allocation state, as decoded from real saves:
 *   blk_bitmap (ino 2)       1 bit per block, MSB first, 1 = in use. Block 0,
 *                            the inode table and the backup header are marked.
 *   ino_bitmap (ino 4)       1 bit per inode, same encoding.
 *   block_addr_table (ino 5) u32 per block (newer saves only):
 *                              block pointed to by a dinode  -> inode number,
 *                                (a directory's data block   -> its parent inode)
 *                              block pointed to by an indirect block
 *                                                            -> 0x80000000 | indirect block
 *                              inode table, block 0, backup  -> 0
 */

typedef struct {
  uint32_t ino;
  uint64_t *blocks;
  size_t n;
  uint64_t size;
} sysfile_t;

typedef struct {
  pfs_t *p;
  sysfile_t blk_bm, ino_bm, bat;
  int has_bat;
  uint64_t max_inodes;
  uint64_t cursor;
} alloc_t;

static int sysfile_load(pfs_t *p, const dents_t *root, const char *name, sysfile_t *sf, int required) {
  memset(sf, 0, sizeof(*sf));
  for (size_t i = 0; i < root->n; ++i) {
    if (strcmp(root->v[i].name, name))
      continue;
    uint8_t *d = get_dinode(p, root->v[i].ino);
    brefs_t refs = {0};
    if (!d || !collect_blocks(p, d, 0, &refs))
      return 0;
    sf->blocks = malloc((refs.n ? refs.n : 1) * sizeof(*sf->blocks));
    if (!sf->blocks) {
      brefs_free(&refs);
      return 0;
    }
    for (size_t k = 0; k < refs.n; ++k)
      if (refs.v[k].level == 0)
        sf->blocks[sf->n++] = refs.v[k].blk;
    brefs_free(&refs);
    sf->ino = root->v[i].ino;
    sf->size = rd64(d + DI_SIZE);
    if (sf->size > (uint64_t)sf->n * p->bs) {
      err("%s is larger than its blocks", name);
      return 0;
    }
    return 1;
  }
  if (required)
    err("system file %s not found", name);
  return !required;
}

static uint8_t *sf_byte(pfs_t *p, const sysfile_t *sf, uint64_t i) {
  if (i >= sf->size)
    return NULL;
  return blk_ptr(p, sf->blocks[i / p->bs]) + i % p->bs;
}

static int bm_get(pfs_t *p, const sysfile_t *sf, uint64_t bit) {
  uint8_t *b = sf_byte(p, sf, bit / 8);
  return b ? (*b >> (7 - bit % 8)) & 1 : 1; /* out of range counts as used */
}

static void bm_set(pfs_t *p, const sysfile_t *sf, uint64_t bit, int v) {
  uint8_t *b = sf_byte(p, sf, bit / 8);
  if (!b)
    return;
  uint8_t mask = (uint8_t)(0x80 >> (bit % 8));
  *b = v ? (uint8_t)(*b | mask) : (uint8_t)(*b & ~mask);
}

static uint32_t bat_get(alloc_t *a, uint64_t blk) {
  uint8_t *b = a->has_bat ? sf_byte(a->p, &a->bat, blk * 4) : NULL;
  return b ? rd32(b) : 0;
}

static void bat_set(alloc_t *a, uint64_t blk, uint32_t v) {
  uint8_t *b = a->has_bat ? sf_byte(a->p, &a->bat, blk * 4) : NULL;
  if (b)
    wr32(b, v);
}

static void alloc_free(alloc_t *a) {
  free(a->blk_bm.blocks);
  free(a->ino_bm.blocks);
  free(a->bat.blocks);
  memset(a, 0, sizeof(*a));
}

static int alloc_init(pfs_t *p, alloc_t *a) {
  dents_t root;
  memset(a, 0, sizeof(*a));
  a->p = p;
  if (!dir_list(p, p->super_root_ino, &root))
    return 0;
  int ok = sysfile_load(p, &root, "blk_bitmap", &a->blk_bm, 1) && sysfile_load(p, &root, "ino_bitmap", &a->ino_bm, 1) &&
           sysfile_load(p, &root, "block_addr_table", &a->bat, 0);
  dents_free(&root);
  if (!ok) {
    alloc_free(a);
    return 0;
  }
  a->has_bat = a->bat.n > 0;
  a->max_inodes = rd64(p->img + HDR_DINODE_COUNT);
  if (a->max_inodes > (uint64_t)p->itab_n * p->inodes_per_block)
    a->max_inodes = (uint64_t)p->itab_n * p->inodes_per_block;
  if (a->blk_bm.size * 8 < p->nblocks)
    warn("block bitmap covers %llu blocks, image has %llu", (unsigned long long)a->blk_bm.size * 8,
         (unsigned long long)p->nblocks);
  a->cursor = 1;
  return 1;
}

static uint64_t count_free_blocks(alloc_t *a) {
  uint64_t n = 0;
  for (uint64_t b = 1; b < a->p->nblocks; ++b)
    if (!is_plain_block(a->p, b) && !bm_get(a->p, &a->blk_bm, b))
      ++n;
  return n;
}

static int alloc_block(alloc_t *a, uint64_t *out) {
  pfs_t *p = a->p;
  for (uint64_t i = 0; i < p->nblocks; ++i) {
    uint64_t b = (a->cursor + i) % p->nblocks;
    if (b == 0 || is_plain_block(p, b) || bm_get(p, &a->blk_bm, b))
      continue;
    bm_set(p, &a->blk_bm, b, 1);
    memset(blk_ptr(p, b), 0, p->bs);
    a->cursor = b + 1;
    *out = b;
    return 1;
  }
  err("the files do not fit: all %llu blocks of the container are in use", (unsigned long long)p->nblocks);
  return 0;
}

static void free_block(alloc_t *a, uint64_t b) {
  bm_set(a->p, &a->blk_bm, b, 0);
  bat_set(a, b, 0);
  if (b < a->cursor)
    a->cursor = b;
}

static int alloc_inode(alloc_t *a, uint32_t *out) {
  for (uint64_t i = 0; i < a->max_inodes; ++i) {
    if (!bm_get(a->p, &a->ino_bm, i)) {
      bm_set(a->p, &a->ino_bm, i, 1);
      *out = (uint32_t)i;
      return 1;
    }
  }
  err("no free inodes left");
  return 0;
}

static void set_entry(pfs_t *p, uint8_t *e, int wide, uint64_t blk) {
  memset(e, 0, 32); /* digest is filled in when the image is signed */
  if (wide)
    wr64(e + 32, blk);
  else
    wr32(e + 32, (uint32_t)blk);
}

/* Inode of a directory's ".." entry (the super-root has none: itself). */
static uint32_t dir_parent(pfs_t *p, uint32_t ino) {
  dents_t ents;
  uint32_t parent = ino;
  if (!dir_list(p, ino, &ents))
    return ino;
  for (size_t i = 0; i < ents.n; ++i)
    if (ents.v[i].type == DIRENT_PARENT || !strcmp(ents.v[i].name, ".."))
      parent = ents.v[i].ino;
  dents_free(&ents);
  return parent;
}

/* BAT value for blocks a dinode points to directly. */
static uint32_t bat_owner(pfs_t *p, uint32_t ino, uint8_t *d) { return is_dir(d) ? dir_parent(p, ino) : ino; }

/*
 * Gives a dinode exactly new_n data blocks: keeps the first ones it already
 * has, frees or allocates the rest, rebuilds the indirect tables and updates
 * the bitmap and BAT. New blocks are zeroed; digests are left for signing.
 */
static int set_block_count(alloc_t *a, uint32_t ino, uint8_t *d, uint64_t new_n, uint32_t owner) {
  pfs_t *p = a->p;
  brefs_t refs = {0};
  uint64_t *od = NULL, *oi = NULL, *nd = NULL, *ni = NULL;
  size_t nod = 0, noi = 0;
  uint64_t old_l1 = 0;
  int ok = 0;

  if (!collect_blocks(p, d, 0, &refs))
    return 0;
  od = malloc((refs.n + 1) * sizeof(*od));
  oi = malloc((refs.n + 1) * sizeof(*oi));
  nd = malloc((new_n + 1) * sizeof(*nd));
  if (!od || !oi || !nd)
    goto done;
  /* Old blocks by role: data, data tables (table 0 first, in order), the table of tables. */
  for (size_t i = 0; i < refs.n; ++i) {
    if (refs.v[i].level == 0)
      od[nod++] = refs.v[i].blk;
    else if (refs.v[i].level == 1)
      oi[noi++] = refs.v[i].blk;
    else
      old_l1 = refs.v[i].blk;
  }

  /* Indirect layout: ind[0] -> table 0; ind[1] -> a table of tables 1..k. */
  size_t per = p->bs / p->ent_size;
  uint64_t tail = new_n > DIRECT_BLOCKS ? new_n - DIRECT_BLOCKS : 0;
  uint64_t tables = (tail + per - 1) / per;
  int has_l1 = tables > 1;
  if (tables > 1 + per) {
    err("file needs triple indirect blocks, which are not supported");
    goto done;
  }
  uint64_t n_ind = tables + (has_l1 ? 1 : 0);
  ni = malloc((n_ind + 1) * sizeof(*ni));
  if (!ni)
    goto done;

  /* Free what is no longer needed first, so the space can be reused. */
  for (uint64_t i = new_n; i < nod; ++i)
    free_block(a, od[i]);
  for (uint64_t t = tables; t < noi; ++t)
    free_block(a, oi[t]);
  if (old_l1 && !has_l1)
    free_block(a, old_l1);

  /* Keep the first data blocks and tables; clear kept tables (rewritten below). */
  for (uint64_t i = 0; i < new_n && i < nod; ++i)
    nd[i] = od[i];
  for (uint64_t t = 0; t < tables; ++t) {
    ni[t] = t < noi ? oi[t] : 0;
    if (ni[t])
      memset(blk_ptr(p, ni[t]), 0, p->bs);
  }
  uint64_t l1 = has_l1 ? old_l1 : 0;
  if (l1)
    memset(blk_ptr(p, l1), 0, p->bs);

  /*
   * Allocate the rest in the console's order: 12 direct blocks, then each
   * table just before the first data block it points to (the table of tables
   * just before table 1).
   */
  for (uint64_t i = 0; i < new_n; ++i) {
    if (i >= DIRECT_BLOCKS && (i - DIRECT_BLOCKS) % per == 0) {
      uint64_t t = (i - DIRECT_BLOCKS) / per;
      if (t >= 1 && !l1 && !alloc_block(a, &l1))
        goto done;
      if (!ni[t] && !alloc_block(a, &ni[t]))
        goto done;
    }
    if (i >= nod && !alloc_block(a, &nd[i]))
      goto done;
  }
  if (has_l1)
    ni[tables] = l1;

  /* Rewrite the dinode's block map. */
  int dwide = p->wide;
  size_t des = 32 + (dwide ? 8 : 4);
  uint8_t *ents = d + DI_UNION + (dwide ? 8 : 4);
  memset(ents, 0, (DIRECT_BLOCKS + 5) * des);
  if (dwide)
    wr64(d + DI_UNION, new_n);
  else
    wr32(d + DI_UNION, (uint32_t)new_n);

  for (uint64_t i = 0; i < new_n && i < DIRECT_BLOCKS; ++i) {
    set_entry(p, ents + i * des, dwide, nd[i]);
    bat_set(a, nd[i], owner);
  }
  for (uint64_t t = 0; t < tables; ++t) {
    uint64_t tb = ni[t];
    uint8_t *base = blk_ptr(p, tb);
    for (size_t k = 0; k < per; ++k) {
      uint64_t idx = DIRECT_BLOCKS + t * per + k;
      if (idx >= new_n)
        break;
      set_entry(p, base + k * p->ent_size, p->wide, nd[idx]);
      bat_set(a, nd[idx], 0x80000000u | (uint32_t)tb);
    }
    bat_set(a, tb, ino);
  }
  if (tables)
    set_entry(p, ents + DIRECT_BLOCKS * des, dwide, ni[0]);
  if (has_l1) {
    uint8_t *base = blk_ptr(p, l1);
    for (uint64_t t = 1; t < tables; ++t)
      set_entry(p, base + (t - 1) * p->ent_size, p->wide, ni[t]);
    bat_set(a, l1, ino);
    set_entry(p, ents + (DIRECT_BLOCKS + 1) * des, dwide, l1);
  }
  ok = 1;

done:
  brefs_free(&refs);
  free(od);
  free(oi);
  free(nd);
  free(ni);
  return ok;
}

static uint32_t dirent_size(size_t name_len) { return (uint32_t)((16 + name_len + 1 + 7) & ~(size_t)7); }

/* Appends a directory entry, growing the directory by a block if needed. */
static int dir_add_entry(alloc_t *a, uint32_t dino, uint32_t ino, uint32_t type, const char *name) {
  pfs_t *p = a->p;
  uint8_t *d = get_dinode(p, dino);
  brefs_t refs = {0};
  size_t ns = strlen(name);
  uint32_t es = dirent_size(ns);
  uint8_t *slot = NULL;

  if (!collect_blocks(p, d, 0, &refs))
    return 0;
  for (size_t i = 0; i < refs.n && !slot; ++i) {
    if (refs.v[i].level != 0)
      continue;
    uint8_t *b = blk_ptr(p, refs.v[i].blk);
    size_t o = 0;
    while (o + 16 <= p->bs && rd32(b + o + 12))
      o += rd32(b + o + 12);
    if (o + es <= p->bs)
      slot = b + o;
  }
  brefs_free(&refs);

  if (!slot) {
    uint64_t n = p->wide ? rd64(d + DI_UNION) : rd32(d + DI_UNION);
    if (!set_block_count(a, dino, d, n + 1, bat_owner(p, dino, d)))
      return 0;
    wr64(d + DI_SIZE, (n + 1) * p->bs);
    if (!collect_blocks(p, d, 0, &refs))
      return 0;
    for (size_t i = 0; i < refs.n; ++i)
      if (refs.v[i].level == 0)
        slot = blk_ptr(p, refs.v[i].blk); /* last data block = the new one */
    brefs_free(&refs);
  }

  memset(slot, 0, es);
  wr32(slot, ino);
  wr32(slot + 4, type);
  wr32(slot + 8, (uint32_t)ns);
  wr32(slot + 12, es);
  memcpy(slot + 16, name, ns);
  return 1;
}

/* Removes a directory entry the way the console does: merge it into the previous one. */
static int dir_remove_entry(pfs_t *p, uint32_t dino, uint32_t ino, const char *name) {
  uint8_t *d = get_dinode(p, dino);
  brefs_t refs = {0};
  int done = 0;

  if (!collect_blocks(p, d, 0, &refs))
    return 0;
  for (size_t i = 0; i < refs.n && !done; ++i) {
    if (refs.v[i].level != 0)
      continue;
    uint8_t *b = blk_ptr(p, refs.v[i].blk);
    size_t o = 0, prev = (size_t)-1;
    while (o + 16 <= p->bs && rd32(b + o + 12)) {
      uint32_t es = rd32(b + o + 12), ns = rd32(b + o + 8);
      if (rd32(b + o) == ino && ns == strlen(name) && !memcmp(b + o + 16, name, ns)) {
        if (prev != (size_t)-1) {
          wr32(b + prev + 12, rd32(b + prev + 12) + es);
        } else { /* first entry in the block: shift the rest down */
          memmove(b + o, b + o + es, p->bs - o - es);
          memset(b + p->bs - es, 0, es);
        }
        done = 1;
        break;
      }
      prev = o;
      o += es;
    }
  }
  brefs_free(&refs);
  if (!done)
    err("directory entry %s not found", name);
  return done;
}

static void set_times(uint8_t *d, uint64_t t) {
  for (int i = 0; i < 4; ++i)
    wr64(d + 0x18 + i * 8, t);
  memset(d + 0x38, 0, 16);
}

/* ---------------------------------------------------- header checks ----- */

typedef struct {
  int header_hash_ok;
  int has_auth;
  int auth_ok; /* -1 = cannot check (no key) */
  uint64_t copy_ctr;
  int auth_slot2_empty; /* never copied: second hash slot all zero */
  int bottom_ok; /* -1 = not applicable / no key */
  int backup_ok; /* -1 = no backup / cannot check */
  int backup_matches_primary;
  int info_ok;
  uint8_t info[HDR_INFO_DATA_SIZE];
} hdr_status_t;

static int auth_decrypt(pfs_t *p, uint8_t out[AUTH_DATA_SIZE]) {
  return aes_cbc_cts(p->ks->auth_code, 16, 0, p->img + AUTH_IV, p->img + AUTH_DATA, out, AUTH_DATA_SIZE);
}

static int header_hash(pfs_t *p, const uint8_t *hdr, uint8_t out[32]) {
  uint8_t cover[PFS_HEADER_SIZE] = {0};
  memcpy(cover, hdr, HDR_HASH_COVER);
  return hmac_sha256_k(&p->hk, cover, sizeof(cover), out);
}

static void header_status(pfs_t *p, hdr_status_t *s) {
  uint8_t hash[32];
  memset(s, 0, sizeof(*s));
  s->auth_ok = s->bottom_ok = s->backup_ok = -1;

  s->header_hash_ok = header_hash(p, p->img, hash) && !memcmp(hash, p->img + HDR_HEADER_HASH, 32);

  s->has_auth = !memcmp(p->img + AUTH_OFFSET, AUTH_MAGIC, 8);
  if (s->has_auth && p->ks->have_auth_code) {
    uint8_t info[AUTH_DATA_SIZE];
    if (auth_decrypt(p, info)) {
      /*
       * Slot 1 always holds the header hash. Slot 2 is filled with it when the
       * system menu exports or copies the save (the copy counter goes up then);
       * a save read straight from the console's file system has slot 2 all
       * zero and copy counter 0.
       */
      s->auth_slot2_empty = is_zero(info + 32, 32);
      s->auth_ok = !memcmp(info, p->img + HDR_HEADER_HASH, 32) &&
                   (s->auth_slot2_empty || !memcmp(info + 32, p->img + HDR_HEADER_HASH, 32));
      s->copy_ctr = rd64(info + 0x40);
    }
  }

  if (p->sd_key_ver > 2 && p->ks->have_hdr_sig)
    s->bottom_ok = hmac_sha256(p->ks->hdr_sig, 16, p->img, HDR_BOTTOM_SIG, hash) &&
                   !memcmp(hash, p->img + HDR_BOTTOM_SIG, 32);

  if (p->has_backup) {
    const uint8_t *b = blk_ptr(p, p->backup_blk);
    int ok = header_hash(p, b, hash) && !memcmp(hash, b + HDR_HEADER_HASH, 32);
    if (p->sd_key_ver > 2 && p->ks->have_hdr_sig)
      ok = ok && hmac_sha256(p->ks->hdr_sig, 16, b, HDR_BOTTOM_SIG, hash) && !memcmp(hash, b + HDR_BOTTOM_SIG, 32);
    s->backup_ok = ok;
    s->backup_matches_primary = !memcmp(b, p->img, HDR_INFO_DATA);
  }

  /*
   * info_data IV: pkg_pfs_tool and save-tool use HDR_DATA_IV (zero);
   * ps4save-rs uses the last 16 bytes of the block. Only the first 16 bytes
   * (the nonce) depend on which one is right.
   */
  if (p->sd_key_ver > 2 && p->ks->have_hdr_data)
    s->info_ok = aes_cbc_cts(p->ks->hdr_data, 16, 0, p->ks->hdr_data_iv, p->img + HDR_INFO_DATA, s->info,
                             HDR_INFO_DATA_SIZE);
}

static const char *yesno(int v) { return v < 0 ? "n/a" : v ? "OK" : "BAD"; }

/* --------------------------------------------------------------- info --- */

typedef struct {
  pfs_t *p;
  char path[1024];
} list_ctx_t;

static void list_tree(pfs_t *p, uint32_t ino, const char *prefix, int depth) {
  dents_t ents;
  if (depth > 32 || !dir_list(p, ino, &ents))
    return;
  for (size_t i = 0; i < ents.n; ++i) {
    dent_t *e = &ents.v[i];
    if (is_dot(e))
      continue;
    uint8_t *d = get_dinode(p, e->ino);
    if (!d)
      continue;
    char path[1024];
    snprintf(path, sizeof(path), "%s%s", prefix, e->name);
    info("  %06o  flags %08x  ino %4u  %10llu  %s%s", rd16(d + DI_MODE), rd32(d + DI_FLAGS), e->ino,
         (unsigned long long)rd64(d + DI_SIZE), path, is_dir(d) ? "/" : "");
    if (is_dir(d)) {
      strncat(path, "/", sizeof(path) - strlen(path) - 1);
      list_tree(p, e->ino, path, depth + 1);
    }
  }
  dents_free(&ents);
}

static int sealed_rev_to_key_ver(int rev) { return rev <= 2 ? 1 : rev - 1; }

void pfs_print_info(pfs_t *p) {
  hdr_status_t s;
  char hex[65];
  header_status(p, &s);

  info("PFS image");
  info("  size            %zu bytes, %llu blocks of 0x%x", p->size, (unsigned long long)p->nblocks, p->bs);
  info("  mode            0x%04x (%s%s-bit%s)", p->mode, p->is_signed ? "signed, " : "", p->wide ? "64" : "32",
       p->is_encrypted ? ", encrypted" : "");
  info("  inodes          %llu (%llu blocks, %u per block)", (unsigned long long)rd64(p->img + HDR_DINODE_COUNT),
       (unsigned long long)p->itab_n, p->inodes_per_block);
  info("  sd_key_ver      %u (sealed key revision %d%s)", p->sd_key_ver, p->sealed_rev,
       sealed_rev_to_key_ver(p->sealed_rev) == (int)p->sd_key_ver ? "" : ", unexpected pairing");
  hex_str(p->img + HDR_CRYPT_SEED, 16, hex);
  info("  crypt seed      %s", hex);
  if (p->has_backup)
    info("  backup header   block %llu", (unsigned long long)p->backup_blk);
  else
    info("  backup header   none");

  info("Checks");
  info("  header hash     %s", yesno(s.header_hash_ok));
  if (s.has_auth)
    info("  auth code       %s (copy counter %llu%s)", yesno(s.auth_ok), (unsigned long long)s.copy_ctr,
         s.auth_slot2_empty ? ", never copied" : "");
  else
    info("  auth code       none");
  info("  bottom sig      %s", yesno(s.bottom_ok));
  if (p->has_backup)
    info("  backup header   %s (%s primary)", yesno(s.backup_ok),
         s.backup_matches_primary ? "same as" : "one commit behind / differs from");

  if (s.info_ok) {
    info("Header info data");
    hex_str(s.info + 0x10, 16, hex);
    info("  open psid digest %s", hex);
    info("  game paid        0x%016llX", (unsigned long long)rd64(s.info + 0x20));
    info("  shellui paid     0x%016llX", (unsigned long long)rd64(s.info + 0x30));
    hex_str(s.info + 0x38, 4, hex);
    info("  partial idps     %s", hex);
  }

  info("Files");
  list_tree(p, p->uroot_ino, "", 0);
}

/* -------------------------------------------------------------- verify -- */

typedef struct {
  unsigned blocks_ok, blocks_bad, inodes;
} verify_ctx_t;

static int verify_refs(pfs_t *p, brefs_t *refs, const char *what, uint32_t ino, verify_ctx_t *v) {
  uint8_t hash[32];
  for (size_t i = 0; i < refs->n; ++i) {
    if (!hmac_sha256_k(&p->hk, blk_ptr(p, refs->v[i].blk), p->bs, hash))
      return 0;
    if (memcmp(hash, refs->v[i].entry, 32)) {
      if (v->blocks_bad < 20)
        err("digest mismatch: %s %u, block %llu (level %d)", what, ino, (unsigned long long)refs->v[i].blk,
            refs->v[i].level);
      ++v->blocks_bad;
    } else {
      ++v->blocks_ok;
    }
  }
  return 1;
}

static int verify_visit(pfs_t *p, uint32_t ino, uint8_t *d, void *ctx) {
  verify_ctx_t *v = ctx;
  brefs_t refs = {0};
  if (!d) {
    err("inode %u not found", ino);
    return 0;
  }
  ++v->inodes;
  int ok = collect_blocks(p, d, 0, &refs) && verify_refs(p, &refs, "inode", ino, v);
  brefs_free(&refs);
  return ok;
}

typedef struct {
  alloc_t *a;
  uint8_t *refcnt;
  unsigned dup, unmarked, ino_unmarked, bat_bad, inodes;
} acheck_t;

static void acheck_block(acheck_t *c, uint64_t b, uint32_t expect_bat, const char *what, uint32_t ino) {
  pfs_t *p = c->a->p;
  if (c->refcnt[b]++) {
    if (c->dup++ < 10)
      err("block %llu is referenced more than once (%s %u)", (unsigned long long)b, what, ino);
  }
  if (!bm_get(p, &c->a->blk_bm, b)) {
    if (c->unmarked++ < 10)
      err("block %llu is in use (%s %u) but free in the block bitmap", (unsigned long long)b, what, ino);
  }
  if (c->a->has_bat && bat_get(c->a, b) != expect_bat) {
    if (c->bat_bad++ < 10)
      warn("block address table entry %llu is %08x, the console would write %08x (%s %u)", (unsigned long long)b,
           bat_get(c->a, b), expect_bat, what, ino);
  }
}

static int acheck_visit(pfs_t *p, uint32_t ino, uint8_t *d, void *ctx) {
  acheck_t *c = ctx;
  brefs_t refs = {0};
  ++c->inodes;
  if (!bm_get(p, &c->a->ino_bm, ino)) {
    if (c->ino_unmarked++ < 10)
      err("inode %u is in use but free in the inode bitmap", ino);
  }
  if (!collect_blocks(p, d, 0, &refs))
    return 0;
  uint32_t owner = bat_owner(p, ino, d);
  for (size_t i = 0; i < refs.n; ++i) {
    bref_t *r = &refs.v[i];
    uint32_t expect = r->level ? ino : r->parent ? 0x80000000u | (uint32_t)r->parent : owner;
    acheck_block(c, r->blk, expect, "inode", ino);
  }
  brefs_free(&refs);
  return 1;
}

/* Cross-checks the block/inode bitmaps and the block address table. Returns problems or -1. */
static int check_allocation(pfs_t *p, unsigned *layout_warnings) {
  alloc_t a;
  acheck_t c;
  brefs_t refs = {0};
  int problems = -1;

  memset(&c, 0, sizeof(c));
  if (!alloc_init(p, &a))
    return -1;
  c.a = &a;
  c.refcnt = calloc(p->nblocks, 1);
  if (!c.refcnt)
    goto done;
  c.refcnt[0] = 1;
  if (p->has_backup)
    c.refcnt[p->backup_blk] = 1;
  if (!bm_get(p, &a.blk_bm, 0) || (p->has_backup && !bm_get(p, &a.blk_bm, p->backup_blk)))
    warn("block 0 or the backup header block is not marked used");

  if (!collect_blocks(p, p->img + HDR_SUPER_ROOT_DINODE, 1, &refs))
    goto done;
  for (size_t i = 0; i < refs.n; ++i)
    acheck_block(&c, refs.v[i].blk, 0, "inode table", 0);
  brefs_free(&refs);
  if (!walk_all(p, acheck_visit, &c))
    goto done;

  uint64_t leaked = 0, orphan_inodes = 0;
  for (uint64_t b = 0; b < p->nblocks; ++b)
    if (!c.refcnt[b] && bm_get(p, &a.blk_bm, b))
      ++leaked;
  for (uint64_t i = 0; i < a.max_inodes; ++i)
    if (bm_get(p, &a.ino_bm, i))
      ++orphan_inodes;
  orphan_inodes = orphan_inodes > c.inodes ? orphan_inodes - c.inodes : 0;

  info("allocation: %llu free blocks, %llu used but unreferenced, %llu unreachable inodes marked used%s",
       (unsigned long long)count_free_blocks(&a), (unsigned long long)leaked, (unsigned long long)orphan_inodes,
       a.has_bat ? "" : ", no block address table");
  if (c.bat_bad)
    info("block address table: %u entries differ from the console's layout", c.bat_bad);
  *layout_warnings += c.bat_bad;
  problems = (int)(c.dup + c.unmarked + c.ino_unmarked);

done:
  brefs_free(&refs);
  free(c.refcnt);
  alloc_free(&a);
  return problems;
}

int pfs_verify(pfs_t *p, int strict) {
  hdr_status_t s;
  verify_ctx_t v = {0};
  brefs_t refs = {0};
  int problems = 0;
  unsigned layout_warnings = 0;

  if (!pfs_materialize(p))
    return -1;
  header_status(p, &s);
  if (!s.header_hash_ok)
    ++problems, err("header hash is invalid");
  if (s.has_auth && s.auth_ok == 0)
    ++problems, err("auth code does not match the header hash");
  if (s.has_auth && s.auth_ok < 0)
    warn("auth code not checked (sd_auth_code_key missing)");
  if (s.bottom_ok == 0)
    ++problems, err("bottom signature is invalid");
  if (p->sd_key_ver > 2 && s.bottom_ok < 0)
    warn("bottom signature not checked (sd_hdr_sig_key missing)");
  if (s.backup_ok == 0)
    ++layout_warnings, warn("backup header is invalid (the console only reads it if the primary header is damaged)");

  if (!collect_blocks(p, p->img + HDR_SUPER_ROOT_DINODE, 1, &refs) || !verify_refs(p, &refs, "inode table", 0, &v)) {
    brefs_free(&refs);
    return -1;
  }
  brefs_free(&refs);
  if (!walk_all(p, verify_visit, &v))
    return -1;
  problems += (int)v.blocks_bad;

  info("header hash %s, auth code %s, bottom sig %s, backup %s", yesno(s.header_hash_ok),
       s.has_auth ? yesno(s.auth_ok) : "none", yesno(s.bottom_ok), yesno(s.backup_ok));
  info("%u inodes reachable, %u block digests OK, %u bad", v.inodes, v.blocks_ok, v.blocks_bad);

  int alloc_problems = check_allocation(p, &layout_warnings);
  if (alloc_problems < 0)
    return -1;
  problems += alloc_problems;
  info("%d error(s), %u layout warning(s)%s", problems, layout_warnings,
       layout_warnings && !strict ? " (use --strict to count warnings as errors)" : "");
  return problems + (strict ? (int)layout_warnings : 0);
}

/* ------------------------------------------------------------- extract -- */

static int read_file_data(pfs_t *p, uint8_t *d, uint8_t **data, uint64_t *size) {
  brefs_t refs = {0};
  uint64_t fsize = rd64(d + DI_SIZE);
  uint8_t *buf = malloc(fsize ? (size_t)fsize : 1);
  if (!buf)
    return 0;
  if (!collect_blocks(p, d, 0, &refs)) {
    free(buf);
    return 0;
  }
  uint64_t off = 0;
  for (size_t i = 0; i < refs.n && off < fsize; ++i) {
    if (refs.v[i].level != 0)
      continue;
    uint64_t n = fsize - off < p->bs ? fsize - off : p->bs;
    memcpy(buf + off, blk_ptr(p, refs.v[i].blk), (size_t)n);
    off += n;
  }
  brefs_free(&refs);
  if (off != fsize) {
    err("file is larger than its allocated blocks");
    free(buf);
    return 0;
  }
  *data = buf;
  *size = fsize;
  return 1;
}

static int extract_dir(pfs_t *p, uint32_t ino, const char *out_dir, unsigned *files, int depth) {
  dents_t ents;
  int ok = 1;
  if (depth > 32 || !mkdirs(out_dir) || !dir_list(p, ino, &ents))
    return 0;
  for (size_t i = 0; i < ents.n && ok; ++i) {
    dent_t *e = &ents.v[i];
    if (is_dot(e))
      continue;
    if (strchr(e->name, '/') || !strcmp(e->name, "") ) {
      err("refusing unsafe file name in image: '%s'", e->name);
      ok = 0;
      break;
    }
    char path[4096];
    uint8_t *d = get_dinode(p, e->ino);
    if (!d || !path_join(path, sizeof(path), out_dir, e->name)) {
      ok = 0;
      break;
    }
    if (is_dir(d)) {
      ok = extract_dir(p, e->ino, path, files, depth + 1);
    } else if (is_reg(d)) {
      uint8_t *data;
      uint64_t size;
      if (rd32(d + DI_FLAGS) & FILE_FLAG_COMPRESSED)
        warn("%s is PFSC-compressed; writing it as stored", path);
      ok = read_file_data(p, d, &data, &size) && write_file(path, data, (size_t)size);
      if (ok) {
        verbose("  %s (%llu bytes)", path, (unsigned long long)size);
        free(data);
        ++*files;
      }
    }
  }
  dents_free(&ents);
  return ok;
}

int pfs_extract(pfs_t *p, const char *out_dir) {
  unsigned files = 0;
  if (!extract_dir(p, p->uroot_ino, out_dir, &files, 0))
    return 0;
  info("extracted %u files to %s", files, out_dir);
  return 1;
}

/* -------------------------------------------------------------- repack -- */

static int ignore_host_name(const char *name) {
  return !strcmp(name, ".") || !strcmp(name, "..") || !strcmp(name, ".DS_Store") || !strncmp(name, "._", 2);
}

static void wr16(uint8_t *b, uint16_t v) {
  b[0] = (uint8_t)v;
  b[1] = (uint8_t)(v >> 8);
}

static uint64_t block_count_of(pfs_t *p, uint8_t *d) { return p->wide ? rd64(d + DI_UNION) : rd32(d + DI_UNION); }

/* Writes data into the file's data blocks (which must already be the right count). */
static int write_file_data(pfs_t *p, uint8_t *d, const uint8_t *data, size_t size) {
  brefs_t refs = {0};
  if (!collect_blocks(p, d, 0, &refs))
    return 0;
  size_t off = 0;
  for (size_t i = 0; i < refs.n; ++i) {
    if (refs.v[i].level != 0)
      continue;
    uint8_t *b = blk_ptr(p, refs.v[i].blk);
    size_t n = size - off < p->bs ? size - off : p->bs;
    memcpy(b, data + off, n);
    memset(b + n, 0, p->bs - n);
    off += n;
  }
  brefs_free(&refs);
  wr64(d + DI_SIZE, size);
  return 1;
}

/* apollo-patcher: repack_file's body, over a buffer rather than a host file. */
static int update_file(alloc_t *a, uint32_t ino, uint8_t *d, const uint8_t *data, size_t size, const char *rel,
                       pfs_repack_stats_t *st) {
  pfs_t *p = a->p;
  uint8_t *cur = NULL;
  uint64_t cur_size = 0;
  int ok = 0;

  if (rd32(d + DI_FLAGS) & FILE_FLAG_COMPRESSED) {
    err("%s is PFSC-compressed; rewriting compressed files is not supported yet", rel);
    return 0;
  }
  if (!read_file_data(p, d, &cur, &cur_size))
    goto done;
  if (cur_size == size && !memcmp(cur, data, size)) {
    ++st->unchanged;
    ok = 1;
    goto done;
  }

  uint64_t allocated = block_count_of(p, d);
  uint64_t needed = (size + p->bs - 1) / p->bs;
  if (needed != allocated && !set_block_count(a, ino, d, needed, ino))
    goto done;
  if (!write_file_data(p, d, data, size))
    goto done;
  info("  updated %s (%llu -> %zu bytes%s)", rel, (unsigned long long)cur_size, size,
       needed != allocated ? ", blocks reallocated" : "");
  ++st->updated;
  ok = 1;

done:
  free(cur);
  return ok;
}

static int repack_file(alloc_t *a, uint32_t ino, uint8_t *d, const char *host, const char *rel, pfs_repack_stats_t *st) {
  uint8_t *data = NULL;
  size_t size = 0;
  if (rd32(d + DI_FLAGS) & FILE_FLAG_COMPRESSED) {
    err("%s is PFSC-compressed; rewriting compressed files is not supported yet", rel);
    return 0;
  }
  if (!read_file(host, &data, &size))
    return 0;
  int ok = update_file(a, ino, d, data, size, rel, st);
  free(data);
  return ok;
}

static int is_sce_sys_dir(pfs_t *p, uint32_t dino) {
  dents_t ents;
  int found = 0;
  if (!dir_list(p, p->uroot_ino, &ents))
    return 0;
  for (size_t i = 0; i < ents.n && !found; ++i)
    found = ents.v[i].ino == dino && !strcmp(ents.v[i].name, "sce_sys");
  dents_free(&ents);
  return found;
}

/*
 * Mode and flags for a new inode. Console saves split in two:
 *   sce_sys and its files:            0775, flags 0x2000C (keystone 0770)
 *   everything the game writes (files
 *   and directories, at any depth):   0777, flags 0xC in most games, 0x2000C in some
 * so a sibling of the same kind is copied when there is one (never sce_sys,
 * never keystone), and the defaults above are used otherwise.
 */
static void new_inode_template(pfs_t *p, uint32_t parent, int want_dir, uint16_t *mode, uint32_t *flags) {
  dents_t ents;
  int in_sce_sys = is_sce_sys_dir(p, parent);
  uint16_t perms = in_sce_sys ? 0775 : 0777;
  *mode = (uint16_t)((want_dir ? FILE_TYPE_DIR : FILE_TYPE_REG) | perms);
  *flags = in_sce_sys ? 0x2000C : 0xC;
  if (!dir_list(p, parent, &ents))
    return;
  for (size_t i = 0; i < ents.n; ++i) {
    if (is_dot(&ents.v[i]))
      continue;
    if (!strcmp(ents.v[i].name, "keystone") || (parent == p->uroot_ino && !strcmp(ents.v[i].name, "sce_sys")))
      continue; /* not representative of game files */
    uint8_t *sd = get_dinode(p, ents.v[i].ino);
    if (!sd || (want_dir ? !is_dir(sd) : !is_reg(sd)))
      continue;
    *mode = rd16(sd + DI_MODE);
    *flags = rd32(sd + DI_FLAGS) & ~(uint32_t)FILE_FLAG_COMPRESSED;
    break;
  }
  dents_free(&ents);
}

/* True for save-data-memory containers: param.sfo's SAVEDATA_DIRECTORY is "sce_sdmemory". */
static int is_sdmemory_container(pfs_t *p) {
  dents_t root, sys;
  uint32_t sys_ino = 0, sfo_ino = 0;
  int result = 0;
  if (!dir_list(p, p->uroot_ino, &root))
    return 0;
  for (size_t i = 0; i < root.n; ++i)
    if (!strcmp(root.v[i].name, "sce_sys"))
      sys_ino = root.v[i].ino;
  dents_free(&root);
  if (!sys_ino || !dir_list(p, sys_ino, &sys))
    return 0;
  for (size_t i = 0; i < sys.n; ++i)
    if (!strcmp(sys.v[i].name, "param.sfo"))
      sfo_ino = sys.v[i].ino;
  dents_free(&sys);
  uint8_t *d = sfo_ino ? get_dinode(p, sfo_ino) : NULL, *data = NULL;
  uint64_t size = 0;
  uint32_t len = 0;
  if (d && read_file_data(p, d, &data, &size)) {
    uint8_t *v = sfo_find(data, (size_t)size, "SAVEDATA_DIRECTORY", &len);
    result = v && len >= 12 && !memcmp(v, "sce_sdmemory", 12) && (len == 12 || v[12] == 0);
    free(data);
  }
  return result;
}

static int valid_name(const char *name) {
  size_t n = strlen(name);
  return n > 0 && n < 256 && !strchr(name, '/') && strcmp(name, ".") && strcmp(name, "..");
}

/* The console writes sce_sys first, and its files in this order; everything else by name. */
static int name_rank(const char *n) {
  static const char *order[] = {"sce_sys", "param.sfo", "sce_paramsfo1", "sce_icon0png1", "icon0.png", "keystone"};
  for (size_t i = 0; i < COUNT_OF(order); ++i)
    if (!strcmp(n, order[i]))
      return (int)i;
  return 100;
}

static int cmp_str(const void *a, const void *b) {
  const char *x = *(char *const *)a, *y = *(char *const *)b;
  int rx = name_rank(x), ry = name_rank(y);
  return rx != ry ? rx - ry : strcmp(x, y);
}

/* Sorted list of host directory entries (caller frees). */
static int host_list(const char *dir_path, char ***names, size_t *count) {
  DIR *dir = opendir(dir_path);
  struct dirent *de;
  size_t n = 0, cap = 0;
  char **v = NULL;
  if (!dir) {
    err("cannot open %s: %s", dir_path, strerror(errno));
    return 0;
  }
  while ((de = readdir(dir)) != NULL) {
    if (ignore_host_name(de->d_name))
      continue;
    if (n == cap) {
      cap = cap ? cap * 2 : 16;
      char **nv = realloc(v, cap * sizeof(*v));
      if (!nv)
        break;
      v = nv;
    }
    v[n++] = strdup(de->d_name);
  }
  closedir(dir);
  qsort(v, n, sizeof(*v), cmp_str);
  *names = v;
  *count = n;
  return 1;
}

static void host_list_free(char **names, size_t count) {
  for (size_t i = 0; i < count; ++i)
    free(names[i]);
  free(names);
}

static int add_tree(alloc_t *a, uint32_t parent, const char *host, const char *name, const char *rel,
                    pfs_repack_stats_t *st, int depth);

static int add_children(alloc_t *a, uint32_t dino, const char *host_dir, const char *rel_dir, pfs_repack_stats_t *st,
                        int depth) {
  char **names;
  size_t n;
  int ok = 1;
  if (!host_list(host_dir, &names, &n))
    return 0;
  for (size_t i = 0; i < n && ok; ++i) {
    char host[4096], rel[4096];
    if (!path_join(host, sizeof(host), host_dir, names[i]))
      ok = 0;
    snprintf(rel, sizeof(rel), "%s/%s", rel_dir, names[i]);
    ok = ok && add_tree(a, dino, host, names[i], rel, st, depth + 1);
  }
  host_list_free(names, n);
  return ok;
}

static int add_tree(alloc_t *a, uint32_t parent, const char *host, const char *name, const char *rel,
                    pfs_repack_stats_t *st, int depth) {
  pfs_t *p = a->p;
  struct stat sb;
  uint32_t ino;
  uint16_t mode;
  uint32_t flags;

  if (depth > 32) {
    err("directory tree too deep at %s", rel);
    return 0;
  }
  if (!valid_name(name)) {
    err("cannot add %s: invalid name", rel);
    return 0;
  }
  if (stat(host, &sb) != 0 || (!S_ISDIR(sb.st_mode) && !S_ISREG(sb.st_mode))) {
    warn("skipping %s: not a regular file or directory", rel);
    return 1;
  }
  int want_dir = S_ISDIR(sb.st_mode);
  new_inode_template(p, parent, want_dir, &mode, &flags);
  int in_sce_sys = !want_dir && is_sce_sys_dir(p, parent);
  if (in_sce_sys && !strcmp(name, "keystone"))
    mode = FILE_TYPE_REG | 0770; /* the console always writes keystone as 0770 */
  if (want_dir && parent == p->uroot_ino && !strcmp(name, "sce_sys")) {
    mode = FILE_TYPE_DIR | 0775;
    flags = 0x2000C;
  }
  if (!want_dir && parent == p->uroot_ino && is_sdmemory_container(p)) {
    mode = FILE_TYPE_REG | 0775; /* memory.dat in 3 of 3 console sce_sdmemory saves */
    flags = 0x2000C;
  }
  if (!alloc_inode(a, &ino))
    return 0;
  uint8_t *d = get_dinode(p, ino);
  memset(d, 0, p->dinode_size);
  wr16(d + DI_MODE, mode);
  wr32(d + DI_FLAGS, flags);
  set_times(d, (uint64_t)time(NULL));

  if (want_dir) {
    wr16(d + 2, 2);
    if (!set_block_count(a, ino, d, 1, parent))
      return 0;
    wr64(d + DI_SIZE, p->bs);
    if (!dir_add_entry(a, ino, ino, DIRENT_THIS, ".") || !dir_add_entry(a, ino, parent, DIRENT_PARENT, ".."))
      return 0;
    if (!dir_add_entry(a, parent, ino, DIRENT_DIR, name))
      return 0;
    uint8_t *pd = get_dinode(p, parent);
    wr16(pd + 2, (uint16_t)(rd16(pd + 2) + 1));
    info("  added %s/", rel);
    ++st->added;
    return add_children(a, ino, host, rel, st, depth);
  }

  uint8_t *data = NULL;
  size_t size = 0;
  if (!read_file(host, &data, &size))
    return 0;
  if (p->sfo_blocks && in_sce_sys && !strcmp(name, "param.sfo")) {
    if (sfo_set_u64(data, size, "SAVEDATA_BLOCKS", p->sfo_blocks))
      info("  set SAVEDATA_BLOCKS to %llu in %s", (unsigned long long)p->sfo_blocks, rel);
    else
      warn("%s has no SAVEDATA_BLOCKS entry to update", rel);
  }
  wr16(d + 2, 1);
  int ok = set_block_count(a, ino, d, (size + p->bs - 1) / p->bs, ino) && write_file_data(p, d, data, size) &&
           dir_add_entry(a, parent, ino, DIRENT_FILE, name);
  free(data);
  if (ok) {
    info("  added %s (%zu bytes, inode %u)", rel, size, ino);
    ++st->added;
  }
  return ok;
}

static int remove_tree(alloc_t *a, uint32_t parent, uint32_t ino, const char *name, const char *rel,
                       pfs_repack_stats_t *st, int depth) {
  pfs_t *p = a->p;
  uint8_t *d = get_dinode(p, ino);
  brefs_t refs = {0};
  if (!d || depth > 32)
    return 0;
  int was_dir = is_dir(d);

  if (was_dir) {
    dents_t ents;
    if (!dir_list(p, ino, &ents))
      return 0;
    int ok = 1;
    for (size_t i = 0; i < ents.n && ok; ++i) {
      if (is_dot(&ents.v[i]))
        continue;
      char crel[4096];
      snprintf(crel, sizeof(crel), "%s/%s", rel, ents.v[i].name);
      ok = remove_tree(a, ino, ents.v[i].ino, ents.v[i].name, crel, st, depth + 1);
    }
    dents_free(&ents);
    if (!ok)
      return 0;
  }

  if (!collect_blocks(p, d, 0, &refs))
    return 0;
  for (size_t i = 0; i < refs.n; ++i)
    free_block(a, refs.v[i].blk);
  brefs_free(&refs);
  bm_set(p, &a->ino_bm, ino, 0);
  memset(d, 0, p->dinode_size);

  if (!dir_remove_entry(p, parent, ino, name))
    return 0;
  if (was_dir) {
    uint8_t *pd = get_dinode(p, parent);
    wr16(pd + 2, (uint16_t)(rd16(pd + 2) - 1));
  }
  info("  removed %s%s", rel, was_dir ? "/" : "");
  ++st->removed;
  return 1;
}

static int repack_dir(alloc_t *a, uint32_t ino, const char *host_dir, const char *rel_dir, const pfs_repack_opts_t *o,
                      pfs_repack_stats_t *st, int depth) {
  pfs_t *p = a->p;
  dents_t ents;
  int ok = 1;
  if (depth > 32 || !dir_list(p, ino, &ents))
    return 0;

  for (size_t i = 0; i < ents.n && ok; ++i) {
    dent_t *e = &ents.v[i];
    if (is_dot(e))
      continue;
    char host[4096], rel[4096];
    struct stat sb;
    uint8_t *d = get_dinode(p, e->ino);
    if (!d || !path_join(host, sizeof(host), host_dir, e->name)) {
      ok = 0;
      break;
    }
    snprintf(rel, sizeof(rel), "%s%s%s", rel_dir, *rel_dir ? "/" : "", e->name);
    if (stat(host, &sb) != 0) {
      if (o->delete_missing)
        ok = remove_tree(a, ino, e->ino, e->name, rel, st, depth + 1);
      else
        warn("%s is not in the input folder; keeping it (use --delete to remove it)", rel);
      continue;
    }
    if (is_dir(d)) {
      if (!S_ISDIR(sb.st_mode)) {
        err("%s is a directory in the image but not in the input folder", rel);
        ok = 0;
      } else {
        ok = repack_dir(a, e->ino, host, rel, o, st, depth + 1);
      }
    } else if (is_reg(d)) {
      if (!S_ISREG(sb.st_mode)) {
        err("%s is a file in the image but not in the input folder", rel);
        ok = 0;
      } else {
        ok = repack_file(a, e->ino, d, host, rel, st);
      }
    }
  }

  /* Host entries that are not in the image yet. */
  char **names = NULL;
  size_t n = 0;
  if (ok && !host_list(host_dir, &names, &n))
    ok = 0;
  for (size_t i = 0; ok && i < n; ++i) {
    int found = 0;
    for (size_t k = 0; k < ents.n && !found; ++k)
      found = !is_dot(&ents.v[k]) && !strcmp(ents.v[k].name, names[i]);
    if (found)
      continue;
    char host[4096], rel[4096];
    if (!path_join(host, sizeof(host), host_dir, names[i])) {
      ok = 0;
      break;
    }
    snprintf(rel, sizeof(rel), "%s%s%s", rel_dir, *rel_dir ? "/" : "", names[i]);
    ok = add_tree(a, ino, host, names[i], rel, st, depth + 1);
  }
  host_list_free(names, n);
  dents_free(&ents);
  return ok;
}

int pfs_repack(pfs_t *p, const char *in_dir, const pfs_repack_opts_t *opts, pfs_repack_stats_t *st) {
  alloc_t a;
  memset(st, 0, sizeof(*st));
  if (!alloc_init(p, &a))
    return 0;
  uint64_t free_before = count_free_blocks(&a);
  int ok = repack_dir(&a, p->uroot_ino, in_dir, "", opts, st, 0);
  if (ok && (st->added || st->removed || free_before != count_free_blocks(&a)))
    info("  free blocks: %llu -> %llu", (unsigned long long)free_before, (unsigned long long)count_free_blocks(&a));
  alloc_free(&a);
  return ok;
}

/* ------------------------------------------- apollo-patcher: buffers -- */

static int find_child(pfs_t *p, uint32_t dino, const char *name, size_t len, uint32_t *out) {
  dents_t ents;
  int found = 0;
  if (!dir_list(p, dino, &ents))
    return 0;
  for (size_t i = 0; i < ents.n && !found; ++i) {
    if (is_dot(&ents.v[i]) || strlen(ents.v[i].name) != len || memcmp(ents.v[i].name, name, len))
      continue;
    *out = ents.v[i].ino;
    found = 1;
  }
  dents_free(&ents);
  return found;
}

/* A path relative to the user root, '/'-separated, to its inode. */
static int lookup_path(pfs_t *p, const char *path, uint32_t *ino_out, uint8_t **d_out) {
  uint32_t ino = p->uroot_ino;
  int depth = 0;
  const char *s = path;

  while (*s == '/')
    ++s;
  if (!*s)
    return 0;
  while (*s) {
    const char *e = strchr(s, '/');
    size_t n = e ? (size_t)(e - s) : strlen(s);
    uint8_t *d = get_dinode(p, ino);
    if (++depth > 32 || n >= sizeof(((dent_t *)0)->name) || !d || !is_dir(d) || !find_child(p, ino, s, n, &ino))
      return 0;
    s += n;
    while (*s == '/')
      ++s;
  }
  *d_out = get_dinode(p, ino);
  *ino_out = ino;
  return *d_out != NULL;
}

static int list_dir(pfs_t *p, uint32_t ino, const char *prefix, pfs_file_fn fn, void *ctx, int depth, int *stop) {
  dents_t ents;
  int ok = 1;
  if (depth > 32 || !dir_list(p, ino, &ents))
    return 0;
  for (size_t i = 0; i < ents.n && ok && !*stop; ++i) {
    dent_t *e = &ents.v[i];
    char rel[4096];
    if (is_dot(e))
      continue;
    /* As extract_dir: a name is one path component, or the caller -- which may
     * write it to disk -- could be steered outside where it meant to write. */
    if (!e->name[0] || strchr(e->name, '/') || strchr(e->name, '\\')) {
      err("refusing unsafe file name in image: '%s'", e->name);
      ok = 0;
      break;
    }
    uint8_t *d = get_dinode(p, e->ino);
    if (!d) {
      ok = 0;
      break;
    }
    snprintf(rel, sizeof(rel), "%s%s%s", prefix, *prefix ? "/" : "", e->name);
    if (is_dir(d))
      ok = list_dir(p, e->ino, rel, fn, ctx, depth + 1, stop);
    else if (is_reg(d) && !fn(ctx, rel, rd64(d + DI_SIZE), rd32(d + DI_FLAGS)))
      *stop = 1;
  }
  dents_free(&ents);
  return ok;
}

int pfs_list_files(pfs_t *p, pfs_file_fn fn, void *ctx) {
  int stop = 0;
  return list_dir(p, p->uroot_ino, "", fn, ctx, 0, &stop);
}

int pfs_read_file(pfs_t *p, const char *path, uint8_t **data, size_t *size) {
  uint32_t ino;
  uint8_t *d;
  uint64_t n;
  if (!lookup_path(p, path, &ino, &d) || !is_reg(d)) {
    err("%s: no such file in the image", path);
    return 0;
  }
  /* The dinode's size is read out of the image: bound it before allocating. */
  if (rd64(d + DI_SIZE) > p->size) {
    err("%s: size %llu is larger than the image", path, (unsigned long long)rd64(d + DI_SIZE));
    return 0;
  }
  if (!read_file_data(p, d, data, &n))
    return 0;
  *size = (size_t)n;
  return 1;
}

int pfs_write_file(pfs_t *p, const char *path, const uint8_t *data, size_t size) {
  uint32_t ino;
  uint8_t *d;
  alloc_t a;
  pfs_repack_stats_t st;
  memset(&st, 0, sizeof(st));
  if (!lookup_path(p, path, &ino, &d) || !is_reg(d)) {
    err("%s: no such file in the image", path);
    return 0;
  }
  if (!alloc_init(p, &a))
    return 0;
  int ok = update_file(&a, ino, d, data, size, path, &st);
  alloc_free(&a);
  return ok;
}

/* --------------------------------------------------------------- build -- */

static int sign_refs(pfs_t *p, brefs_t *refs) {
  /* Bottom-up: data blocks first, then the indirect blocks that hold their digests. */
  for (int level = 0; level <= 2; ++level)
    for (size_t i = 0; i < refs->n; ++i)
      if (refs->v[i].level == level && !hmac_sha256_k(&p->hk, blk_ptr(p, refs->v[i].blk), p->bs, refs->v[i].entry))
        return 0;
  return 1;
}

static int sign_visit(pfs_t *p, uint32_t ino, uint8_t *d, void *ctx) {
  brefs_t refs = {0};
  if (!d)
    return 0;
  int ok = collect_blocks(p, d, 0, &refs) && sign_refs(p, &refs);
  brefs_free(&refs);
  return ok;
}

static int sign_header_block(pfs_t *p, uint8_t *hdr) {
  /* bottom_signature = HMAC(HDR_SIG_KEY, header[0:0x580]) for sd_key_ver > 2 */
  if (p->sd_key_ver <= 2)
    return 1;
  if (!p->ks->have_hdr_sig) {
    err("sd_hdr_sig_key is needed to sign this save");
    return 0;
  }
  return hmac_sha256(p->ks->hdr_sig, 16, hdr, HDR_BOTTOM_SIG, hdr + HDR_BOTTOM_SIG);
}

static int sign_header_block(pfs_t *p, uint8_t *hdr);

/* Auth code, info data, bottom signature and backup header of a new container, then encryption. */
static int finish_new_container(pfs_t *p, int64_t copy_ctr, uint8_t **out, size_t *out_size) {
  if (p->sd_key_ver >= 2) {
    uint8_t info[AUTH_DATA_SIZE] = {0};
    if (!p->ks->have_auth_code) {
      err("sd_auth_code_key is needed to create a save with key version %u", p->sd_key_ver);
      return 0;
    }
    memcpy(p->img + AUTH_OFFSET, AUTH_MAGIC, 8);
    wr32(p->img + AUTH_OFFSET + 8, 1);
    wr32(p->img + AUTH_OFFSET + 12, 1);
    if (!crypto_random(p->img + AUTH_IV, 16))
      return 0;
    memcpy(info, p->img + HDR_HEADER_HASH, 32);
    memcpy(info + 32, p->img + HDR_HEADER_HASH, 32);
    wr64(info + 0x40, copy_ctr >= 0 ? (uint64_t)copy_ctr : 1);
    if (!aes_cbc_cts(p->ks->auth_code, 16, 1, p->img + AUTH_IV, info, p->img + AUTH_DATA, AUTH_DATA_SIZE))
      return 0;
  }
  if (p->sd_key_ver > 2) {
    if (!p->ks->have_hdr_data) {
      err("sd_hdr_data_key is needed to create a save with key version %u", p->sd_key_ver);
      return 0;
    }
    if (!crypto_random(p->new_info, 16)) /* nonce */
      return 0;
    if (!aes_cbc_cts(p->ks->hdr_data, 16, 1, p->ks->hdr_data_iv, p->new_info, p->img + HDR_INFO_DATA,
                     HDR_INFO_DATA_SIZE))
      return 0;
  }
  if (!sign_header_block(p, p->img))
    return 0;
  memcpy(blk_ptr(p, p->backup_blk), p->img, PFS_HEADER_SIZE);

  uint8_t *enc = malloc(p->size);
  if (!enc)
    return 0;
  memcpy(enc, p->img, p->size);
  if (!crypt_blocks(p, enc, 1)) {
    free(enc);
    return 0;
  }
  *out = enc;
  *out_size = p->size;
  return 1;
}

int pfs_build(pfs_t *p, int64_t copy_ctr, uint8_t **out, size_t *out_size) {
  brefs_t refs = {0};

  if (!pfs_materialize(p))
    return 0;

  /* 1. Block digests: every reachable inode, then the inode table itself. */
  if (!walk_all(p, sign_visit, NULL))
    return 0;
  if (!collect_blocks(p, p->img + HDR_SUPER_ROOT_DINODE, 1, &refs) || !sign_refs(p, &refs)) {
    brefs_free(&refs);
    return 0;
  }
  brefs_free(&refs);

  /* 2. header_hash */
  if (!header_hash(p, p->img, p->img + HDR_HEADER_HASH))
    return 0;
  int header_changed = memcmp(p->img, p->orig_header, HDR_INFO_DATA) != 0;

  if (p->creating)
    return finish_new_container(p, copy_ctr, out, out_size);

  /* 3. Auth code: both hash slots follow header_hash; IV is kept. */
  if (!memcmp(p->img + AUTH_OFFSET, AUTH_MAGIC, 8) && (header_changed || copy_ctr >= 0)) {
    uint8_t info[AUTH_DATA_SIZE];
    if (!p->ks->have_auth_code) {
      err("sd_auth_code_key is needed to update the auth code");
      return 0;
    }
    if (!auth_decrypt(p, info))
      return 0;
    memcpy(info, p->img + HDR_HEADER_HASH, 32);
    if (!is_zero(info + 32, 32)) /* keep an empty slot 2 empty: the save has never been copied */
      memcpy(info + 32, p->img + HDR_HEADER_HASH, 32);
    if (copy_ctr >= 0)
      wr64(info + 0x40, (uint64_t)copy_ctr);
    if (!aes_cbc_cts(p->ks->auth_code, 16, 1, p->img + AUTH_IV, info, p->img + AUTH_DATA, AUTH_DATA_SIZE))
      return 0;
  } else if (copy_ctr >= 0) {
    warn("image has no auth code; --copy-ctr ignored");
  }

  /* 4. Bottom signature (info_data ciphertext is kept as is). */
  if (!sign_header_block(p, p->img))
    return 0;

  /* 5. Backup header: refresh it only when the primary actually changed. */
  if (p->has_backup && header_changed) {
    uint8_t *b = blk_ptr(p, p->backup_blk);
    memcpy(b, p->img, HDR_INFO_DATA); /* fields + super-root dinode + header_hash */
    if (!sign_header_block(p, b))
      return 0;
    verbose("refreshed backup header in block %llu", (unsigned long long)p->backup_blk);
  }

  /* 6. Encrypt a copy. */
  uint8_t *enc = malloc(p->size);
  if (!enc)
    return 0;
  memcpy(enc, p->img, p->size);
  if (!crypt_blocks(p, enc, 1)) {
    free(enc);
    return 0;
  }
  *out = enc;
  *out_size = p->size;
  return 1;
}
