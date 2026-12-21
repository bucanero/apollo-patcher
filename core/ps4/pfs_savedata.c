/* See pfs_savedata.h. The PFS work itself is sdtool's, in the files beside this one. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pfs_savedata.h"

#include "keys.h"
#include "pfs.h"
#include "sealedkey.h"
#include "util.h"

/* Block 0 offsets this needs without opening anything (pfs.c has the rest). */
#define HDR_MAGIC       0x008
#define HDR_MODE        0x01C
#define HDR_BLOCK_SIZE  0x020
#define HDR_DATA_BLOCKS 0x038   /* 0x028 is nblock, which holds 1 */
#define HDR_SD_KEY_VER  0x36C
#define AUTH_OFFSET     0x7F90
static const uint8_t AUTH_MAGIC[8] = {0x79, 0x2B, 0x1A, 0xC1, 0xBB, 0x9B, 0x9A, 0x45};

struct apfs_keys {
    keyset_t ks;
};

typedef struct {
    char    *path;
    uint64_t size;
    uint32_t flags;
} file_ent_t;

struct apfs {
    pfs_t         pfs;
    apfs_header_t hdr;
    int           rev;
    file_ent_t   *files;
    int           nfiles, cap;
};

/* ---- messages ----------------------------------------------------------- */

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L && !defined(__STDC_NO_THREADS__)
static _Thread_local char s_last[512];
#else
static char s_last[512];
#endif
static apfs_log_fn s_user_log;

static void sink(int level, const char *msg) {
    if (level == SDTOOL_LOG_ERR)
        snprintf(s_last, sizeof s_last, "%s", msg);
    if (s_user_log && level != SDTOOL_LOG_VERBOSE)
        s_user_log(level, msg);
}

/* sdtool prints to stdout/stderr until it is given somewhere else to go.
 * Called at the start of every operation, which is also where the last
 * operation's error stops being this one's. */
static void hook(void) { sdtool_set_log(sink); s_last[0] = '\0'; }

static int fail(int code, const char *why) {
    if (why) snprintf(s_last, sizeof s_last, "%s", why);
    return code;
}

void apfs_set_log(apfs_log_fn fn) { s_user_log = fn; sdtool_set_log(sink); }
const char *apfs_last_error(void) { return s_last; }

const char *apfs_strerror(int err) {
    switch (err) {
    case APFS_OK:              return "ok";
    case APFS_ERR_ARG:         return "bad argument";
    case APFS_ERR_FORMAT:      return "not a PS4 save image or sealed key";
    case APFS_ERR_KEYS:        return "the key file lacks a key this save needs";
    case APFS_ERR_BADKEY:      return "the keys do not open this save, or it is damaged";
    case APFS_ERR_MISSING:     return "no such file in the save";
    case APFS_ERR_UNSUPPORTED: return "not supported";
    case APFS_ERR_MEMORY:      return "out of memory";
    default:                   return "failed";
    }
}

/* ---- random, for sdtool's create path ----------------------------------- */

static apfs_random_fn s_random;
void apfs_set_random(apfs_random_fn fn) { s_random = fn; }

/* crypto.c is built with SDTOOL_PLATFORM_RANDOM and calls this. */
int sdtool_platform_random(uint8_t *buf, size_t len);
int sdtool_platform_random(uint8_t *buf, size_t len) {
    return s_random ? s_random(buf, len) : 0;
}

/* ---- keys --------------------------------------------------------------- */

static int popcount32(uint32_t v) {
    int n = 0;
    for (; v; v &= v - 1) n++;
    return n;
}

int apfs_keys_count(const apfs_keys_t *keys) {
    if (!keys) return 0;
    const keyset_t *k = &keys->ks;
    return popcount32(k->have_sealed_enc) + popcount32(k->have_sealed_sign)
         + popcount32(k->have_content) + k->have_auth_code + k->have_hdr_sig
         + k->have_hdr_data + k->have_open_psid_sig;
}

int apfs_keys_parse(const char *text, size_t len, apfs_keys_t **out) {
    if (!out || (!text && len)) return APFS_ERR_ARG;
    *out = NULL;
    hook();

    apfs_keys_t *k = calloc(1, sizeof *k);
    if (!k) return APFS_ERR_MEMORY;
    if (!keys_parse(text ? text : "", len, "key file", &k->ks)) {
        free(k);
        return fail(APFS_ERR_MEMORY, NULL);
    }
    /* Nothing that opens a sealed key and nothing that decrypts an image:
     * whatever this file is, it is not one of these. */
    if (!(k->ks.have_sealed_enc & k->ks.have_sealed_sign) || !k->ks.have_content) {
        free(k);
        return fail(APFS_ERR_KEYS, "the file holds no PS4 save data keys "
                    "(sealed_key_enc_key_N, sealed_key_sign_key_N, sd_content_key_N)");
    }
    *out = k;
    return APFS_OK;
}

void apfs_keys_free(apfs_keys_t *keys) {
    if (!keys) return;
    memset(keys, 0, sizeof *keys);
    free(keys);
}

/* "1-10", "1, 3, 5-9": which bits of a 1-based key set are present. */
static void ranges(uint32_t bits, int max, char *out, size_t len) {
    size_t o = 0;
    out[0] = '\0';
    for (int i = 1; i <= max; i++) {
        if (!(bits & (1u << (i - 1)))) continue;
        int j = i;
        while (j < max && (bits & (1u << j))) j++;
        int n = j > i ? snprintf(out + o, len - o, "%s%d-%d", o ? ", " : "", i, j)
                      : snprintf(out + o, len - o, "%s%d", o ? ", " : "", i);
        if (n < 0 || (size_t)n >= len - o) return;
        o += (size_t)n;
        i = j;
    }
}

void apfs_keys_describe(const apfs_keys_t *keys, char *out, size_t len) {
    char rev[64], ver[64];
    if (!out || !len) return;
    if (!keys) { snprintf(out, len, "no keys"); return; }
    const keyset_t *k = &keys->ks;
    ranges(k->have_sealed_enc & k->have_sealed_sign, SEALED_KEY_REVISIONS, rev, sizeof rev);
    ranges(k->have_content, CONTENT_KEY_VERSIONS, ver, sizeof ver);
    snprintf(out, len, "sealed key revision%s %s, content key version%s %s%s%s",
             strchr(rev, '-') || strchr(rev, ',') ? "s" : "", rev[0] ? rev : "none",
             strchr(ver, '-') || strchr(ver, ',') ? "s" : "", ver[0] ? ver : "none",
             k->have_auth_code ? ", auth code" : "",
             k->have_hdr_sig ? ", header signature" : "");
}

/* ---- recognising one ---------------------------------------------------- */

int apfs_is_sealed_key(const uint8_t *data, size_t len) {
    return data && len == APFS_SEALED_KEY_LEN && memcmp(data, "pfsSKKey", 8) == 0;
}

int apfs_header(const uint8_t *image, size_t len, apfs_header_t *out) {
    if (!image || !out) return APFS_ERR_ARG;
    memset(out, 0, sizeof *out);
    if (len < APFS_HEADER_LEN || rd64(image + HDR_MAGIC) != PFS_MAGIC)
        return APFS_ERR_FORMAT;

    const uint16_t mode = rd16(image + HDR_MODE);
    out->block_size = rd32(image + HDR_BLOCK_SIZE);
    out->blocks     = rd64(image + HDR_DATA_BLOCKS);
    out->key_ver    = rd32(image + HDR_SD_KEY_VER);
    out->is_signed  = (mode & 1) != 0;
    out->encrypted  = (mode & 4) != 0;
    if (out->block_size < 0x1000 || out->block_size > 0x200000 ||
        (out->block_size & (out->block_size - 1)))
        return APFS_ERR_FORMAT;
    return APFS_OK;
}

static int ends_with(const char *s, size_t n, const char *tail) {
    size_t k = strlen(tail);
    return n >= k && memcmp(s + n - k, tail, k) == 0;
}

int apfs_sealed_key_name(const char *image_leaf, char *out, size_t out_len) {
    if (!image_leaf || !out || !out_len) return APFS_ERR_ARG;
    const char *stem = strncmp(image_leaf, "sdimg_", 6) == 0 ? image_leaf + 6 : image_leaf;
    if (!*stem || strchr(stem, '/') || strchr(stem, '\\')) return APFS_ERR_ARG;
    int n = snprintf(out, out_len, "%s.bin", stem);
    return n > 0 && (size_t)n < out_len ? APFS_OK : APFS_ERR_ARG;
}

int apfs_image_name(const char *sealed_leaf, int candidate, char *out, size_t out_len) {
    if (!sealed_leaf || !out || !out_len || candidate < 0 || candidate > 1) return APFS_ERR_ARG;
    const size_t n = strlen(sealed_leaf);
    if (!ends_with(sealed_leaf, n, ".bin") || n == 4 ||
        strchr(sealed_leaf, '/') || strchr(sealed_leaf, '\\'))
        return APFS_ERR_ARG;
    int w = snprintf(out, out_len, "%s%.*s", candidate == 1 ? "sdimg_" : "",
                     (int)(n - 4), sealed_leaf);
    return w > 0 && (size_t)w < out_len ? APFS_OK : APFS_ERR_ARG;
}

static void add_missing(char *out, size_t len, size_t *o, const char *name) {
    if (!out || !len || *o >= len) return;
    int n = snprintf(out + *o, len - *o, "%s%s", *o ? ", " : "", name);
    if (n > 0) *o += (size_t)n < len - *o ? (size_t)n : len - *o - 1;
}

int apfs_need_keys(const apfs_keys_t *keys, const uint8_t *image, size_t image_len,
                   const uint8_t *sealed, size_t sealed_len, int for_writing,
                   char *missing, size_t missing_len) {
    apfs_header_t h;
    size_t o = 0;
    char name[40];

    if (missing && missing_len) missing[0] = '\0';
    if (!keys) return APFS_ERR_ARG;
    if (!apfs_is_sealed_key(sealed, sealed_len) || apfs_header(image, image_len, &h) != APFS_OK)
        return APFS_ERR_FORMAT;

    const keyset_t *k = &keys->ks;
    const int rev = rd16(sealed + 8);
    if (rev < 1 || rev > SEALED_KEY_REVISIONS || h.key_ver < 1 || h.key_ver > CONTENT_KEY_VERSIONS)
        return APFS_ERR_UNSUPPORTED;

    const uint32_t rbit = 1u << (rev - 1);
    if (!(k->have_sealed_enc & rbit)) {
        snprintf(name, sizeof name, "sealed_key_enc_key_%d", rev);
        add_missing(missing, missing_len, &o, name);
    }
    if (!(k->have_sealed_sign & rbit)) {
        snprintf(name, sizeof name, "sealed_key_sign_key_%d", rev);
        add_missing(missing, missing_len, &o, name);
    }
    if (!(k->have_content & (1u << (h.key_ver - 1)))) {
        snprintf(name, sizeof name, "sd_content_key_%u", h.key_ver);
        add_missing(missing, missing_len, &o, name);
    }
    int lacking = o > 0;
    if (for_writing) {
        /* The auth code is in block 0, which a scanner may not have read: when
         * it cannot be seen, a key version that has one is assumed to. */
        const int has_auth = image_len >= AUTH_OFFSET + 8
                           ? memcmp(image + AUTH_OFFSET, AUTH_MAGIC, 8) == 0
                           : h.key_ver >= 2;
        if (has_auth && !k->have_auth_code) {
            add_missing(missing, missing_len, &o, "sd_auth_code_key");
            lacking = 1;
        }
        if (h.key_ver > 2 && !k->have_hdr_sig) {
            add_missing(missing, missing_len, &o, "sd_hdr_sig_key");
            lacking = 1;
        }
    }
    return lacking ? APFS_ERR_KEYS : APFS_OK;
}

/* ---- opening one -------------------------------------------------------- */

static int collect(void *ctx, const char *path, uint64_t size, uint32_t flags) {
    apfs_t *a = (apfs_t *)ctx;
    if (a->nfiles == a->cap) {
        int cap = a->cap ? a->cap * 2 : 16;
        file_ent_t *v = realloc(a->files, (size_t)cap * sizeof *v);
        if (!v) return 0;
        a->files = v;
        a->cap = cap;
    }
    char *p = malloc(strlen(path) + 1);
    if (!p) return 0;
    strcpy(p, path);
    a->files[a->nfiles].path  = p;
    a->files[a->nfiles].size  = size;
    a->files[a->nfiles].flags = (flags & PFS_FILE_COMPRESSED) ? APFS_FILE_COMPRESSED : 0;
    a->nfiles++;
    return 1;
}

void apfs_close(apfs_t *a) {
    if (!a) return;
    pfs_close(&a->pfs);
    for (int i = 0; i < a->nfiles; i++) free(a->files[i].path);
    free(a->files);
    free(a);
}

int apfs_open(const apfs_keys_t *keys, const uint8_t *image, size_t image_len,
              const uint8_t *sealed, size_t sealed_len, int flags, apfs_t **out) {
    uint8_t mkey[32];
    char missing[256];
    int rc;

    if (!out) return APFS_ERR_ARG;
    *out = NULL;
    if (!keys || !image || !sealed) return APFS_ERR_ARG;
    hook();
    s_last[0] = '\0';

    if (!apfs_is_sealed_key(sealed, sealed_len))
        return fail(APFS_ERR_FORMAT, "the sealed key is not 96 bytes starting \"pfsSKKey\"");

    apfs_t *a = calloc(1, sizeof *a);
    if (!a) return APFS_ERR_MEMORY;

    if (apfs_header(image, image_len, &a->hdr) != APFS_OK) {
        apfs_close(a);
        return fail(APFS_ERR_FORMAT, "not a PFS image (no PFS magic in block 0)");
    }
    if (!a->hdr.is_signed) {
        apfs_close(a);
        return fail(APFS_ERR_UNSUPPORTED, "unsigned PFS images are not supported");
    }
    rc = apfs_need_keys(keys, image, image_len, sealed, sealed_len, 0, missing, sizeof missing);
    if (rc == APFS_ERR_KEYS) {
        char why[320];
        snprintf(why, sizeof why, "the key file has no %s", missing);
        apfs_close(a);
        return fail(APFS_ERR_KEYS, why);
    }
    if (rc != APFS_OK) {
        apfs_close(a);
        return fail(rc, "unsupported sealed key revision or content key version");
    }

    /* Both of these check an HMAC before trusting what they decrypt, so a
     * failure here means the keys are not this console's -- or the file is
     * damaged, which from here looks the same. */
    if (!sealedkey_unseal(&keys->ks, sealed, sealed_len, mkey, &a->rev)) {
        apfs_close(a);
        return APFS_ERR_BADKEY;
    }
    if (!pfs_open_ex(&a->pfs, image, image_len, mkey, a->rev, &keys->ks,
                     (flags & APFS_OPEN_LAZY) != 0)) {
        memset(mkey, 0, sizeof mkey);
        rc = strncmp(s_last, "header hash", 11) == 0 ? APFS_ERR_BADKEY : APFS_ERR_FAILED;
        apfs_close(a);
        return rc;
    }
    memset(mkey, 0, sizeof mkey);

    if (!pfs_list_files(&a->pfs, collect, a)) {
        apfs_close(a);
        return APFS_ERR_FAILED;
    }
    *out = a;
    return APFS_OK;
}

const apfs_header_t *apfs_info(const apfs_t *a) { return a ? &a->hdr : NULL; }
int apfs_sealed_revision(const apfs_t *a) { return a ? a->rev : 0; }
int apfs_file_count(const apfs_t *a) { return a ? a->nfiles : 0; }

int apfs_file_at(const apfs_t *a, int i, apfs_file_t *out) {
    if (!a || !out || i < 0 || i >= a->nfiles) return APFS_ERR_ARG;
    out->path  = a->files[i].path;
    out->size  = a->files[i].size;
    out->flags = a->files[i].flags;
    return APFS_OK;
}

int apfs_find(const apfs_t *a, const char *path) {
    if (!a || !path) return -1;
    for (int i = 0; i < a->nfiles; i++)
        if (strcmp(a->files[i].path, path) == 0) return i;
    return -1;
}

int apfs_read(apfs_t *a, const char *path, uint8_t **out, size_t *out_len) {
    if (!a || !path || !out || !out_len) return APFS_ERR_ARG;
    *out = NULL;
    *out_len = 0;
    if (apfs_find(a, path) < 0) return APFS_ERR_MISSING;
    hook();
    return pfs_read_file(&a->pfs, path, out, out_len) ? APFS_OK : APFS_ERR_FAILED;
}

int apfs_replace(apfs_t *a, const char *path, const uint8_t *data, size_t len) {
    if (!a || !path || (!data && len)) return APFS_ERR_ARG;
    const int i = apfs_find(a, path);
    if (i < 0) return APFS_ERR_MISSING;
    if (a->files[i].flags & APFS_FILE_COMPRESSED)
        return fail(APFS_ERR_UNSUPPORTED, "the file is PFSC-compressed, which cannot be rewritten");
    hook();
    static const uint8_t none = 0;
    if (!pfs_write_file(&a->pfs, path, data ? data : &none, len))
        return APFS_ERR_FAILED;
    a->files[i].size = len;
    return APFS_OK;
}

int apfs_build(apfs_t *a, uint8_t **out, size_t *out_len) {
    if (!a || !out || !out_len) return APFS_ERR_ARG;
    *out = NULL;
    *out_len = 0;
    hook();
    /* Asked first so the answer is "which key", not sdtool's message from
     * half way through re-signing. */
    const keyset_t *k = a->pfs.ks;
    if (memcmp(a->pfs.img + AUTH_OFFSET, AUTH_MAGIC, 8) == 0 && !k->have_auth_code)
        return fail(APFS_ERR_KEYS, "the key file has no sd_auth_code_key, which writing this save needs");
    if (a->pfs.sd_key_ver > 2 && !k->have_hdr_sig)
        return fail(APFS_ERR_KEYS, "the key file has no sd_hdr_sig_key, which writing this save needs");
    /* -1 keeps the auth code's copy counter, as the console left it. */
    return pfs_build(&a->pfs, -1, out, out_len) ? APFS_OK : APFS_ERR_FAILED;
}

/* ---- a whole save at once, through a folder ------------------------------ */

static void forget_files(apfs_t *a) {
    for (int i = 0; i < a->nfiles; i++) free(a->files[i].path);
    a->nfiles = 0;
}

int apfs_extract_dir(apfs_t *a, const char *dir) {
    if (!a || !dir || !*dir) return APFS_ERR_ARG;
    hook();
    return pfs_extract(&a->pfs, dir) ? APFS_OK : APFS_ERR_FAILED;
}

int apfs_repack_dir(apfs_t *a, const char *dir, apfs_repack_stats_t *stats) {
    pfs_repack_opts_t opts;
    pfs_repack_stats_t st;

    if (stats) memset(stats, 0, sizeof *stats);
    if (!a || !dir || !*dir) return APFS_ERR_ARG;
    hook();
    memset(&opts, 0, sizeof opts);   /* never delete: see the header */
    memset(&st, 0, sizeof st);

    const int ok = pfs_repack(&a->pfs, dir, &opts, &st);
    /* Files may have been added, and sizes changed: list them again, from
     * the image, rather than patching the old list up. */
    forget_files(a);
    if (!pfs_list_files(&a->pfs, collect, a) && ok) return APFS_ERR_FAILED;
    if (stats) {
        stats->updated   = st.updated;
        stats->unchanged = st.unchanged;
        stats->added     = st.added;
    }
    return ok ? APFS_OK : APFS_ERR_FAILED;
}

int apfs_verify(apfs_t *a) {
    if (!a) return APFS_ERR_ARG;
    hook();
    const int n = pfs_verify(&a->pfs, 0);
    return n < 0 ? APFS_ERR_FAILED : n;
}

void apfs_free(void *p) { free(p); }
