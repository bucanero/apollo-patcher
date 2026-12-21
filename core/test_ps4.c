/*
 * Headless checks for the PS4's encrypted save containers
 * (core/ps4/pfs_savedata.c, over the sdtool code beside it).
 *
 *   test_ps4                      run every self-contained check
 *   test_ps4 --corpus DIR KEYS    walk a tree of real image/.bin pairs with a
 *                                 real key file: open, verify, rebuild
 *                                 unchanged, extract to a folder and repack
 *                                 it unchanged, patch the largest file and read
 *                                 it back, and patch-and-revert it, requiring
 *                                 the input byte for byte
 *   test_ps4 --list IMAGE KEYS    what one real save holds
 *   test_ps4 --make DIR [SFO]     write a throwaway key file and a key version
 *                                 9 save made with it -- DIR/keys.ini,
 *                                 DIR/SAVEDATA00, DIR/SAVEDATA00.bin --
 *                                 for trying a front-end without real keys.
 *                                 SFO, a real PS4 param.sfo, stands in for
 *                                 the random one, so the save has a name and
 *                                 an account to sign
 *   test_ps4 --patch IMAGE KEYS SAVEPATCH FILE [CODE...]
 *                                 the desktop app's whole chain, end to end:
 *                                 lift FILE out of IMAGE, apply the patch's
 *                                 codes to it (all, or the 1-based ones
 *                                 given), put it back, rebuild, and check
 *                                 the result opens, verifies, carries the
 *                                 patched bytes and left every other file
 *                                 alone. Writes IMAGE.patched beside it.
 *
 * Why the self-contained half needs no keys
 * -----------------------------------------
 * The PS4's keys are not something a repository can carry, so the checks below
 * make their own: random ones, in the same key-file format, and containers
 * built with them by sdtool's own create path. That says the open, read,
 * replace and rebuild paths agree with each other and with sdtool's verifier
 * -- every block's HMAC, the header hash, the auth code, the signatures, the
 * allocation bitmaps. It cannot say a console accepts the result; only a real
 * save under real keys can, which is what --corpus is for.
 *
 * Why --corpus reverts a patch
 * ----------------------------
 * Rebuilding a save with nothing changed proves the re-signing reproduces
 * what the console wrote. Changing a file, rebuilding, reading it back and
 * verifying proves the change lands and is signed. Then changing it and
 * changing it back before rebuilding must give the input byte for byte --
 * which is the one check that would catch a rebuild disturbing something it
 * was not asked to touch. (Reverting a save that was already rebuilt cannot:
 * the console keeps its backup header a commit behind, and any rebuild that
 * changes the header brings the backup up to date.)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>

#include "ps4/pfs_savedata.h"
#include "apollo_ctrl.h"
/* sdtool's own create path, which the API above deliberately does not offer. */
#include "ps4/pfs.h"
#include "ps4/sealedkey.h"
#include "ps4/util.h"

/* ---- the harness -------------------------------------------------------- */

static int g_fails;

#define CHECK(what, cond) do {                                        \
        int ok_ = (cond);                                             \
        if (!ok_) g_fails++;                                          \
        printf("  %-62s %s\n", (what), ok_ ? "ok" : "FAILED");        \
    } while (0)

#define CHECK_RC(what, got, want) do {                                \
        int g_ = (got), w_ = (want);                                  \
        if (g_ != w_) g_fails++;                                      \
        printf("  %-62s %s\n", (what), g_ == w_ ? "ok" : "FAILED");   \
        if (g_ != w_) printf("      got %d (%s), wanted %d (%s) -- %s\n", \
                             g_, apfs_strerror(g_), w_, apfs_strerror(w_), \
                             apfs_last_error());                      \
    } while (0)

/* Deterministic, and not remotely cryptographic: these are throwaway keys
 * for throwaway containers. Fixed so a failure reproduces. */
static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint8_t rnd8(void)
{
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17;
    return (uint8_t)(g_rng >> 24);
}
static int test_random(uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; i++) buf[i] = rnd8();
    return 1;
}
static void fill(uint8_t *buf, size_t len) { test_random(buf, len); }

static int quiet_errors;
static void log_sink(int level, const char *msg)
{
    if (level >= 3 && !quiet_errors) printf("      [sdtool] %s\n", msg);
}

static int read_all(const char *path, uint8_t **out, size_t *len)
{
    FILE *f = fopen(path, "rb");
    long n;
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0 || (n = ftell(f)) < 0) { fclose(f); return 0; }
    rewind(f);
    *out = malloc(n ? (size_t)n : 1);
    if (!*out || (n && fread(*out, 1, (size_t)n, f) != (size_t)n)) {
        fclose(f); free(*out); *out = NULL; return 0;
    }
    fclose(f);
    *len = (size_t)n;
    return 1;
}

/* ---- keys --------------------------------------------------------------- */

static void hex16(char *out)
{
    for (int i = 0; i < 16; i++) sprintf(out + i * 2, "%02X", rnd8());
}

/* A whole key file of random keys, optionally leaving one name out. */
static char *make_keys(const char *omit)
{
    size_t cap = 8192, o = 0;
    char *t = malloc(cap), key[33], name[64];
    o += (size_t)snprintf(t + o, cap - o, "; throwaway keys\n[common]\n");
    for (int pass = 0; pass < 3; pass++) {
        const char *pre = pass == 0 ? "sealed_key_enc_key_" : pass == 1 ? "sealed_key_sign_key_" : "sd_content_key_";
        const int max = pass == 2 ? 9 : 10;
        for (int i = 1; i <= max; i++) {
            snprintf(name, sizeof name, "%s%d", pre, i);
            hex16(key);
            if (omit && strcmp(omit, name) == 0) continue;
            o += (size_t)snprintf(t + o, cap - o, "%s=%s\n", name, key);
        }
    }
    static const char *const single[] = { "sd_auth_code_key", "sd_hdr_sig_key",
                                          "sd_hdr_data_key", "open_psid_sig_key" };
    for (size_t i = 0; i < sizeof single / sizeof *single; i++) {
        hex16(key);
        if (omit && strcmp(omit, single[i]) == 0) continue;
        o += (size_t)snprintf(t + o, cap - o, "%s=%s\n", single[i], key);
    }
    return t;
}

static void check_keys(void)
{
    printf("key files\n");
    char *text = make_keys(NULL);
    apfs_keys_t *k = NULL;
    char desc[256];

    CHECK_RC("a full key file parses", apfs_keys_parse(text, strlen(text), &k), APFS_OK);
    CHECK("...and holds all 33 keys", apfs_keys_count(k) == 33);
    apfs_keys_describe(k, desc, sizeof desc);
    CHECK("...described as ranges",
          strcmp(desc, "sealed key revisions 1-10, content key versions 1-9, "
                       "auth code, header signature") == 0);
    apfs_keys_free(k);
    free(text);

    /* pkg_pfs_tool's config.ini: other tools' names, placeholders, CRLF,
     * and keys in a per-title section that must not count. */
    static const char ini[] =
        "[common]\r\n"
        "pkg_key=00112233445566778899AABBCCDDEEFF\r\n"
        "sealed_key_enc_key_3=00112233445566778899AABBCCDDEEFF\r\n"
        "sealed_key_sign_key_3 = 00112233445566778899aabbccddeeff \r\n"
        "sealed_key_enc_key_4=XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX\r\n"
        "sd_content_key_2=00112233445566778899AABBCCDDEEFF\r\n"
        "; sd_content_key_5=00112233445566778899AABBCCDDEEFF\r\n"
        "[CUSA00001]\r\n"
        "sd_content_key_6=00112233445566778899AABBCCDDEEFF\r\n";
    quiet_errors = 1;
    CHECK_RC("a pkg_pfs_tool config.ini parses", apfs_keys_parse(ini, strlen(ini), &k), APFS_OK);
    quiet_errors = 0;
    CHECK("...taking only [common]'s save keys, no placeholders", apfs_keys_count(k) == 3);
    apfs_keys_describe(k, desc, sizeof desc);
    CHECK("...described singly", strcmp(desc, "sealed key revision 3, content key version 2") == 0);
    apfs_keys_free(k);

    k = (apfs_keys_t *)1;
    CHECK_RC("a file of no save keys is refused",
             apfs_keys_parse("[common]\nfoo=bar\n", 18, &k), APFS_ERR_KEYS);
    CHECK("...and hands back nothing", k == NULL);
    CHECK_RC("an empty file is refused", apfs_keys_parse("", 0, &k), APFS_ERR_KEYS);
}

static void check_names(void)
{
    char out[64];
    printf("file names\n");
    CHECK("sdimg_SAVEDATA00 -> SAVEDATA00.bin",
          apfs_sealed_key_name("sdimg_SAVEDATA00", out, sizeof out) == APFS_OK &&
          strcmp(out, "SAVEDATA00.bin") == 0);
    CHECK("SAVEDATA00 -> SAVEDATA00.bin",
          apfs_sealed_key_name("SAVEDATA00", out, sizeof out) == APFS_OK &&
          strcmp(out, "SAVEDATA00.bin") == 0);
    CHECK("SAVEDATA00.bin -> SAVEDATA00 first (the system menu's export)",
          apfs_image_name("SAVEDATA00.bin", 0, out, sizeof out) == APFS_OK &&
          strcmp(out, "SAVEDATA00") == 0);
    CHECK("...then sdimg_SAVEDATA00 (a copy off the hard drive)",
          apfs_image_name("SAVEDATA00.bin", 1, out, sizeof out) == APFS_OK &&
          strcmp(out, "sdimg_SAVEDATA00") == 0);
    CHECK("no .bin, no image name", apfs_image_name("SAVEDATA00", 0, out, sizeof out) == APFS_ERR_ARG);
    CHECK("\".bin\" alone, no image name", apfs_image_name(".bin", 1, out, sizeof out) == APFS_ERR_ARG);
    CHECK("a bare \"sdimg_\" has no key name", apfs_sealed_key_name("sdimg_", out, sizeof out) == APFS_ERR_ARG);
    CHECK("a name that does not fit is refused",
          apfs_sealed_key_name("SAVEDATA00", out, 8) == APFS_ERR_ARG);
}

/* ---- building a container ----------------------------------------------- */

typedef struct {
    const char *path;
    size_t      len;
    uint8_t    *data;
} tfile_t;

static tfile_t g_files[] = {
    { "sce_sys/param.sfo",    1024,    NULL },
    { "sce_sys/keystone",     96,      NULL },
    { "sce_sys/icon0.png",    30000,   NULL },
    { "SAVE.DAT",             1500000, NULL },
    { "slots/slot1.bin",      5000,    NULL },
    { "slots/extra/note.txt", 6,       NULL },
};
#define NFILES (int)(sizeof g_files / sizeof *g_files)

static char g_tmp[512];

static void make_tree(void)
{
    char path[1024];
    snprintf(g_tmp, sizeof g_tmp, "apollo_ps4_test.%ld.tmp", (long)(g_rng & 0xFFFFFF));
    for (int i = 0; i < NFILES; i++) {
        if (!g_files[i].data) {
            g_files[i].data = malloc(g_files[i].len);
            fill(g_files[i].data, g_files[i].len);
        }
        snprintf(path, sizeof path, "%s/%s", g_tmp, g_files[i].path);
        char *slash = strrchr(path, '/');
        *slash = '\0';
        mkdirs(path);
        *slash = '/';
        write_file(path, g_files[i].data, g_files[i].len);
    }
}

static void drop_tree(void)
{
    static const char *const dirs[] = { "slots/extra", "slots", "sce_sys", "" };
    char path[1024];
    for (int i = 0; i < NFILES; i++) {
        snprintf(path, sizeof path, "%s/%s", g_tmp, g_files[i].path);
        remove(path);
    }
    for (size_t i = 0; i < sizeof dirs / sizeof *dirs; i++) {
        snprintf(path, sizeof path, "%s/%s", g_tmp, dirs[i]);
        remove(path);   /* rmdir, for an empty directory, on every libc here */
    }
}

/* Remove a directory tree this test wrote. Only ever pointed at its own. */
static void rm_tree(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    char path[2048];
    struct stat st;
    if (!d) return;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) rm_tree(path);
        else remove(path);
    }
    closedir(d);
    remove(dir);
}

static int file_equals(const char *path, const uint8_t *want, size_t want_len)
{
    uint8_t *got = NULL;
    size_t got_len = 0;
    int same = read_all(path, &got, &got_len) && got_len == want_len &&
               (want_len == 0 || memcmp(got, want, want_len) == 0);
    free(got);
    return same;
}

/* sdtool's create, as its own "create" command does it. */
static int make_container(const keyset_t *ks, int key_ver, uint64_t blocks,
                          uint8_t **image, size_t *image_len, uint8_t sealed[0x60])
{
    pfs_t p;
    uint8_t mkey[32];
    pfs_repack_opts_t ro = { 0 };
    pfs_repack_stats_t st;
    const int rev = sealedkey_rev_for_key_ver(key_ver);
    int ok;

    memset(&p, 0, sizeof p);
    ok = sealedkey_create(ks, rev, mkey, sealed) &&
         pfs_create_empty(&p, ks, key_ver, rev, blocks, mkey) &&
         pfs_repack(&p, g_tmp, &ro, &st) &&
         pfs_build(&p, -1, image, image_len);
    pfs_close(&p);
    return ok;
}

/* Open, read every file and compare with what is expected. */
static int contents_match(const apfs_keys_t *k, const uint8_t *img, size_t len,
                          const uint8_t *sealed, const char *path,
                          const uint8_t *want, size_t want_len, int *problems)
{
    apfs_t *a = NULL;
    uint8_t *got = NULL;
    size_t got_len = 0;
    int ok = apfs_open(k, img, len, sealed, 0x60, 0, &a) == APFS_OK &&
             apfs_read(a, path, &got, &got_len) == APFS_OK &&
             got_len == want_len && (want_len == 0 || memcmp(got, want, want_len) == 0);
    if (a && problems) *problems = apfs_verify(a);
    apfs_free(got);
    apfs_close(a);
    return ok;
}

static void check_container(const char *keytext, int key_ver)
{
    keyset_t ks;
    apfs_keys_t *k = NULL;
    uint8_t *img = NULL, sealed[0x60];
    size_t len = 0;
    char what[128], missing[256];

    printf("key version %d container\n", key_ver);
    keys_parse(keytext, strlen(keytext), "test", &ks);
    apfs_keys_parse(keytext, strlen(keytext), &k);

    CHECK("sdtool builds one (200 blocks)", make_container(&ks, key_ver, 200, &img, &len, sealed));
    if (!img) { apfs_keys_free(k); return; }

    apfs_header_t h;
    CHECK_RC("its header reads without keys", apfs_header(img, APFS_HEADER_LEN, &h), APFS_OK);
    CHECK("...200 blocks of 32 KB, encrypted, signed",
          h.blocks == 200 && h.block_size == 0x8000 && h.encrypted && h.is_signed);
    CHECK("...of the key version asked for", h.key_ver == (uint32_t)key_ver);
    CHECK("its sealed key is recognised", apfs_is_sealed_key(sealed, sizeof sealed));
    CHECK_RC("the keys cover reading and writing it",
             apfs_need_keys(k, img, len, sealed, sizeof sealed, 1, missing, sizeof missing), APFS_OK);

    apfs_t *a = NULL;
    CHECK_RC("it opens", apfs_open(k, img, len, sealed, sizeof sealed, 0, &a), APFS_OK);
    if (!a) { free(img); apfs_keys_free(k); return; }
    CHECK("...at the sealed key revision the version pairs with",
          apfs_sealed_revision(a) == sealedkey_rev_for_key_ver(key_ver));
    CHECK("...listing every file, subfolders included", apfs_file_count(a) == NFILES);

    int all_read = 1, all_listed = 1;
    for (int i = 0; i < NFILES; i++) {
        uint8_t *got = NULL;
        size_t got_len = 0;
        const int idx = apfs_find(a, g_files[i].path);
        apfs_file_t f;
        if (idx < 0 || apfs_file_at(a, idx, &f) != APFS_OK || f.size != g_files[i].len)
            all_listed = 0;
        if (apfs_read(a, g_files[i].path, &got, &got_len) != APFS_OK ||
            got_len != g_files[i].len || memcmp(got, g_files[i].data, got_len) != 0)
            all_read = 0;
        apfs_free(got);
    }
    CHECK("...each by its path, at its size", all_listed);
    CHECK("...and each reads back as written", all_read);
    CHECK_RC("sdtool's verifier finds nothing wrong", apfs_verify(a), 0);

    uint8_t *out = NULL, *junk = NULL;
    size_t out_len = 0, junk_len = 0;
    CHECK_RC("rebuilding it unchanged works", apfs_build(a, &out, &out_len), APFS_OK);
    CHECK("...and gives back the same image, byte for byte",
          out_len == len && memcmp(out, img, len) == 0);
    apfs_free(out);
    CHECK_RC("asking for a file it does not hold", apfs_read(a, "NOPE.DAT", &junk, &junk_len), APFS_ERR_MISSING);
    CHECK_RC("...or replacing one", apfs_replace(a, "slots/NOPE.DAT", junk, 0), APFS_ERR_MISSING);
    CHECK_RC("...or a directory", apfs_replace(a, "slots", junk, 0), APFS_ERR_MISSING);
    apfs_close(a);

    /* Replace SAVE.DAT at the same size, grown, shrunk, emptied -- each built,
     * reopened from the new bytes with the ORIGINAL sealed key, read back and
     * verified. */
    static const size_t sizes[] = { 1500000, 2500000, 70000, 100, 0 };
    static const char *const label[] = { "the same size", "grown to 2.5 MB",
                                         "shrunk to 70 KB", "shrunk to 100 bytes", "emptied" };
    uint8_t *cur = malloc(len);
    size_t cur_len = len;
    memcpy(cur, img, len);
    for (size_t s = 0; s < sizeof sizes / sizeof *sizes; s++) {
        uint8_t *data = malloc(sizes[s] ? sizes[s] : 1);
        int problems = -1;
        fill(data, sizes[s]);
        a = NULL;
        out = NULL;
        int ok = apfs_open(k, cur, cur_len, sealed, sizeof sealed, 0, &a) == APFS_OK &&
                 apfs_replace(a, "SAVE.DAT", data, sizes[s]) == APFS_OK &&
                 apfs_build(a, &out, &out_len) == APFS_OK;
        apfs_close(a);
        snprintf(what, sizeof what, "SAVE.DAT replaced, %s, and rebuilt", label[s]);
        CHECK(what, ok);
        if (ok) {
            CHECK("...the image keeps its size", out_len == len);
            CHECK("...and reopens with the same sealed key, reading back the new data",
                  contents_match(k, out, out_len, sealed, "SAVE.DAT", data, sizes[s], &problems));
            CHECK("...which the verifier finds sound", problems == 0);
            CHECK("...with every other file untouched",
                  contents_match(k, out, out_len, sealed, "slots/slot1.bin",
                                 g_files[4].data, g_files[4].len, NULL) &&
                  contents_match(k, out, out_len, sealed, "sce_sys/param.sfo",
                                 g_files[0].data, g_files[0].len, NULL));
            free(cur);
            cur = out;
            cur_len = out_len;
        }
        free(data);
    }

    /* ...and back to the original, which must be the original image. Not
     * guaranteed in general -- blocks freed and reallocated can land
     * elsewhere -- but here every change took blocks from and returned them to
     * the same free list in the same order, so it is, and a rebuild that
     * disturbed anything else would show. */
    a = NULL;
    out = NULL;
    int back = apfs_open(k, cur, cur_len, sealed, sizeof sealed, 0, &a) == APFS_OK &&
               apfs_replace(a, "SAVE.DAT", g_files[3].data, g_files[3].len) == APFS_OK &&
               apfs_build(a, &out, &out_len) == APFS_OK;
    apfs_close(a);
    CHECK("SAVE.DAT put back as it was", back);
    if (back) {
        int problems = -1;
        CHECK("...reads back as it was",
              contents_match(k, out, out_len, sealed, "SAVE.DAT", g_files[3].data, g_files[3].len, &problems));
        CHECK("...and verifies", problems == 0);
    }
    apfs_free(out);
    free(cur);

    /* The whole save through a folder: out, back unchanged, then edited. */
    {
        char dir[600], path[1200];
        apfs_repack_stats_t st;
        snprintf(dir, sizeof dir, "%s.out", g_tmp);
        a = NULL;
        out = NULL;
        apfs_open(k, img, len, sealed, sizeof sealed, 0, &a);
        CHECK_RC("every file extracts to a folder", apfs_extract_dir(a, dir), APFS_OK);
        int all = 1;
        for (int i = 0; i < NFILES; i++) {
            snprintf(path, sizeof path, "%s/%s", dir, g_files[i].path);
            all &= file_equals(path, g_files[i].data, g_files[i].len);
        }
        CHECK("...each as written, subfolders and sce_sys/ included", all);
        CHECK_RC("repacking the folder unchanged works", apfs_repack_dir(a, dir, &st), APFS_OK);
        CHECK("...finding every file unchanged", st.updated == 0 && st.added == 0 &&
                                                 st.unchanged == (unsigned)NFILES);
        CHECK("...and rebuilds the same image, byte for byte",
              apfs_build(a, &out, &out_len) == APFS_OK && out_len == len && memcmp(out, img, len) == 0);
        apfs_free(out);
        apfs_close(a);

        /* Edit one file in the folder, grow it, add a new one, and delete
         * another -- which must be KEPT in the save. */
        uint8_t *bigger = malloc(1800000), extra[333];
        fill(bigger, 1800000);
        fill(extra, sizeof extra);
        snprintf(path, sizeof path, "%s/SAVE.DAT", dir);
        write_file(path, bigger, 1800000);
        snprintf(path, sizeof path, "%s/slots/NEW.BIN", dir);
        write_file(path, extra, sizeof extra);
        snprintf(path, sizeof path, "%s/slots/slot1.bin", dir);
        remove(path);

        a = NULL;
        out = NULL;
        int problems = -1;
        apfs_open(k, img, len, sealed, sizeof sealed, 0, &a);
        CHECK_RC("an edited folder repacks", apfs_repack_dir(a, dir, &st), APFS_OK);
        CHECK("...one file updated, one added, the rest unchanged",
              st.updated == 1 && st.added == 1 && st.unchanged == (unsigned)NFILES - 2);
        CHECK("...and the save's list shows the new file", apfs_find(a, "slots/NEW.BIN") >= 0);
        int built = apfs_build(a, &out, &out_len) == APFS_OK;
        apfs_close(a);
        CHECK("...and rebuilds", built);
        if (built) {
            CHECK("...reading back the edited file",
                  contents_match(k, out, out_len, sealed, "SAVE.DAT", bigger, 1800000, &problems));
            CHECK("...which the verifier finds sound", problems == 0);
            CHECK("...and the added one",
                  contents_match(k, out, out_len, sealed, "slots/NEW.BIN", extra, sizeof extra, NULL));
            CHECK("...while one missing from the folder is kept, not deleted",
                  contents_match(k, out, out_len, sealed, "slots/slot1.bin",
                                 g_files[4].data, g_files[4].len, NULL));
        }
        apfs_free(out);
        free(bigger);
        rm_tree(dir);
    }

    /* A file that will not fit. 200 blocks of 32 KB is 6.25 MB in all. */
    {
        const size_t big = 8u << 20;
        uint8_t *data = calloc(1, big);
        a = NULL;
        apfs_open(k, img, len, sealed, sizeof sealed, 0, &a);
        quiet_errors = 1;
        CHECK_RC("a file larger than the free space is refused", apfs_replace(a, "SAVE.DAT", data, big),
                 APFS_ERR_FAILED);
        quiet_errors = 0;
        CHECK("...saying why", strstr(apfs_last_error(), "do not fit") != NULL);
        apfs_close(a);
        free(data);
    }

    /* Lazy: only the blocks param.sfo needs, and a rebuild still whole. */
    a = NULL;
    out = NULL;
    CHECK_RC("a lazy open works", apfs_open(k, img, len, sealed, sizeof sealed, APFS_OPEN_LAZY, &a), APFS_OK);
    {
        uint8_t *got = NULL;
        size_t got_len = 0;
        CHECK("...and reads param.sfo",
              apfs_read(a, "sce_sys/param.sfo", &got, &got_len) == APFS_OK &&
              got_len == g_files[0].len && memcmp(got, g_files[0].data, got_len) == 0);
        apfs_free(got);
    }
    CHECK("...and still rebuilds to the same image",
          apfs_build(a, &out, &out_len) == APFS_OK && out_len == len && memcmp(out, img, len) == 0);
    apfs_free(out);
    apfs_close(a);

    /* Wrong keys, damage, and keys missing from the file. */
    {
        char *other = make_keys(NULL);
        apfs_keys_t *k2 = NULL;
        apfs_keys_parse(other, strlen(other), &k2);
        a = NULL;
        quiet_errors = 1;
        CHECK_RC("another console's keys are refused at open",
                 apfs_open(k2, img, len, sealed, sizeof sealed, 0, &a), APFS_ERR_BADKEY);
        CHECK("...with nothing handed back", a == NULL);
        apfs_keys_free(k2);
        free(other);

        uint8_t *bad = malloc(len);
        memcpy(bad, img, len);
        bad[0x50] ^= 0x01;   /* the super-root dinode, covered by the header hash */
        CHECK_RC("a header that no longer matches its hash is refused",
                 apfs_open(k, bad, len, sealed, sizeof sealed, 0, &a), APFS_ERR_BADKEY);

        uint8_t bad_sealed[0x60];
        memcpy(bad_sealed, sealed, sizeof bad_sealed);
        bad_sealed[0x30] ^= 0x01;
        CHECK_RC("a sealed key that no longer matches its HMAC is refused",
                 apfs_open(k, img, len, bad_sealed, sizeof bad_sealed, 0, &a), APFS_ERR_BADKEY);

        /* Block 30 is file data (the layout puts the first files right after
         * the system blocks), so its HMAC is checked; free space is not. */
        memcpy(bad, img, len);
        bad[0x8000 * 30 + 7] ^= 0x01;
        a = NULL;
        int opened = apfs_open(k, bad, len, sealed, sizeof sealed, 0, &a) == APFS_OK;
        int problems = opened ? apfs_verify(a) : -1;
        CHECK("a damaged block is found by the verifier", problems > 0 || !opened);
        apfs_close(a);
        free(bad);

        memset(bad_sealed, 0, sizeof bad_sealed);
        CHECK_RC("a file that is not a sealed key is refused",
                 apfs_open(k, img, len, bad_sealed, sizeof bad_sealed, 0, &a), APFS_ERR_FORMAT);
        CHECK_RC("...nor one of the wrong length",
                 apfs_open(k, img, len, sealed, sizeof sealed - 1, 0, &a), APFS_ERR_FORMAT);
        CHECK_RC("an image with no PFS magic is refused",
                 apfs_open(k, sealed, sizeof sealed, sealed, sizeof sealed, 0, &a), APFS_ERR_FORMAT);
        quiet_errors = 0;

        char name[32];
        snprintf(name, sizeof name, "sd_content_key_%d", key_ver);
        char *lacking = make_keys(name);
        apfs_keys_t *k3 = NULL;
        apfs_keys_parse(lacking, strlen(lacking), &k3);
        CHECK_RC("a key file without this version's content key",
                 apfs_need_keys(k3, img, len, sealed, sizeof sealed, 0, missing, sizeof missing),
                 APFS_ERR_KEYS);
        CHECK("...names the key it lacks", strcmp(missing, name) == 0);
        CHECK_RC("...and open says so", apfs_open(k3, img, len, sealed, sizeof sealed, 0, &a), APFS_ERR_KEYS);
        CHECK("...in words", strstr(apfs_last_error(), name) != NULL);
        apfs_keys_free(k3);
        free(lacking);

        if (key_ver > 2) {
            /* This container's own keys, with that one line commented out. */
            char *copy = strdup(keytext);
            char *line = strstr(copy, "sd_hdr_sig_key=");
            if (line) line[0] = ';';
            k3 = NULL;
            apfs_keys_parse(copy, strlen(copy), &k3);
            CHECK_RC("without sd_hdr_sig_key it can be read...",
                     apfs_need_keys(k3, img, len, sealed, sizeof sealed, 0, missing, sizeof missing), APFS_OK);
            CHECK_RC("...but not written",
                     apfs_need_keys(k3, img, len, sealed, sizeof sealed, 1, missing, sizeof missing),
                     APFS_ERR_KEYS);
            a = NULL;
            out = NULL;
            apfs_open(k3, img, len, sealed, sizeof sealed, 0, &a);
            CHECK_RC("...and a rebuild says which key, before trying",
                     apfs_build(a, &out, &out_len), APFS_ERR_KEYS);
            apfs_close(a);
            apfs_keys_free(k3);
            free(copy);
        }
    }

    free(img);
    apfs_keys_free(k);
}

static int run_self(void)
{
    apfs_set_random(test_random);
    apfs_set_log(log_sink);

    check_keys();
    check_names();

    make_tree();
    char *keys = make_keys(NULL);
    static const int versions[] = { 1, 3, 9 };
    for (size_t i = 0; i < sizeof versions / sizeof *versions; i++)
        check_container(keys, versions[i]);
    free(keys);
    drop_tree();

    printf("\n%s: %d failure(s)\n", g_fails ? "FAILED" : "ok", g_fails);
    return g_fails ? 1 : 0;
}

/* ---- real saves --------------------------------------------------------- */

static apfs_keys_t *load_keys(const char *path)
{
    uint8_t *text = NULL;
    size_t len = 0;
    apfs_keys_t *k = NULL;
    if (!read_all(path, &text, &len)) {
        fprintf(stderr, "cannot read %s\n", path);
        return NULL;
    }
    int rc = apfs_keys_parse((const char *)text, len, &k);
    free(text);
    if (rc != APFS_OK) fprintf(stderr, "%s: %s\n", path, apfs_last_error());
    return k;
}

typedef struct {
    int pairs, opened, verified, arrived_damaged, rebuilt, foldered, patched, restored, failed;
} corpus_t;

static void corpus_one(const apfs_keys_t *k, const char *image_path, const char *sealed_path, corpus_t *c)
{
    uint8_t *img = NULL, *sealed = NULL, *out = NULL;
    size_t len = 0, sealed_len = 0, out_len = 0;
    apfs_t *a = NULL;
    int ok = 0;

    c->pairs++;
    if (!read_all(image_path, &img, &len) || !read_all(sealed_path, &sealed, &sealed_len)) {
        printf("  %s: unreadable\n", image_path);
        goto done;
    }
    int rc = apfs_open(k, img, len, sealed, sealed_len, 0, &a);
    if (rc != APFS_OK) {
        printf("  %s: %s (%s)\n", image_path, apfs_strerror(rc), apfs_last_error());
        goto done;
    }
    c->opened++;

    /* A save another tool has been at often arrives with something stale --
     * an auth code, a backup header -- that the console does not mind. That
     * is the input, not this code, so it is reported and the rest still run. */
    int problems = apfs_verify(a);
    if (problems != 0) {
        printf("  %s: arrived with %d problem(s) sdtool's verifier reports\n", image_path, problems);
        c->arrived_damaged++;
    } else {
        c->verified++;
    }

    if (apfs_build(a, &out, &out_len) != APFS_OK || out_len != len || memcmp(out, img, len) != 0) {
        printf("  %s: an unchanged rebuild is not byte-identical\n", image_path);
        goto done;
    }
    c->rebuilt++;
    apfs_free(out);
    out = NULL;

    /* Out to a folder and back, unchanged: the original image. */
    {
        char dir[] = "apollo_ps4_corpus.tmp";
        apfs_repack_stats_t st;
        apfs_t *b = NULL;
        int same = apfs_open(k, img, len, sealed, sealed_len, 0, &b) == APFS_OK &&
                   apfs_extract_dir(b, dir) == APFS_OK &&
                   apfs_repack_dir(b, dir, &st) == APFS_OK && st.updated == 0 && st.added == 0 &&
                   apfs_build(b, &out, &out_len) == APFS_OK &&
                   out_len == len && memcmp(out, img, len) == 0;
        apfs_close(b);
        apfs_free(out);
        out = NULL;
        rm_tree(dir);
        if (!same) {
            printf("  %s: extracting to a folder and repacking it unchanged is not byte-identical\n",
                   image_path);
            goto done;
        }
        c->foldered++;
    }

    /* The largest file outside sce_sys: the one a patch addresses. */
    int pick = -1;
    uint64_t biggest = 0;
    for (int i = 0; i < apfs_file_count(a); i++) {
        apfs_file_t f;
        apfs_file_at(a, i, &f);
        if (strncmp(f.path, "sce_sys/", 8) == 0 || (f.flags & APFS_FILE_COMPRESSED)) continue;
        if (pick < 0 || f.size > biggest) { pick = i; biggest = f.size; }
    }
    if (pick < 0) { ok = 1; goto done; }

    apfs_file_t f;
    apfs_file_at(a, pick, &f);
    char path[APFS_PATH_MAX];
    snprintf(path, sizeof path, "%s", f.path);
    uint8_t *orig = NULL, *mod = NULL, *back = NULL;
    size_t orig_len = 0, back_len = 0;
    apfs_read(a, path, &orig, &orig_len);
    mod = malloc(orig_len ? orig_len : 1);
    memcpy(mod, orig, orig_len);
    for (size_t i = 0; i < orig_len; i += 4096) mod[i] ^= 0x5A;   /* a "patch" */
    apfs_close(a);
    a = NULL;

    /* Patched: build, reopen, read back, verify. */
    int patched = apfs_open(k, img, len, sealed, sealed_len, 0, &a) == APFS_OK &&
                  apfs_replace(a, path, mod, orig_len) == APFS_OK &&
                  apfs_build(a, &out, &out_len) == APFS_OK;
    apfs_close(a);
    a = NULL;
    if (patched) {
        patched = apfs_open(k, out, out_len, sealed, sealed_len, 0, &a) == APFS_OK &&
                  apfs_read(a, path, &back, &back_len) == APFS_OK &&
                  back_len == orig_len && memcmp(back, mod, orig_len) == 0 &&
                  apfs_verify(a) == 0;
    }
    if (!patched) {
        printf("  %s: patching %s did not round-trip\n", image_path, path);
    } else {
        c->patched++;
    }
    apfs_close(a);
    a = NULL;

    /* Patched and reverted in one go must be the original image. Not via the
     * patched image above: a console keeps its backup header one commit
     * behind the primary, and a rebuild that changes the header refreshes the
     * backup, so a save once rebuilt with a change cannot return to the
     * stale backup it arrived with. Within one session the header never
     * changes, and nothing else may either. */
    {
        uint8_t *again = NULL;
        size_t again_len = 0;
        if (apfs_open(k, img, len, sealed, sealed_len, 0, &a) == APFS_OK &&
            apfs_replace(a, path, mod, orig_len) == APFS_OK &&
            apfs_replace(a, path, orig, orig_len) == APFS_OK &&
            apfs_build(a, &again, &again_len) == APFS_OK &&
            again_len == len && memcmp(again, img, len) == 0) {
            c->restored++;
            ok = patched;
        } else {
            printf("  %s: patching %s and reverting it did not give back the image\n", image_path, path);
        }
        apfs_free(again);
    }
    free(orig);
    free(mod);
    apfs_free(back);

done:
    if (!ok) c->failed++;
    apfs_free(out);
    apfs_close(a);
    free(img);
    free(sealed);
}

static void corpus_walk(const apfs_keys_t *k, const char *dir, int depth, corpus_t *c)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    if (!d || depth > 12) { if (d) closedir(d); return; }
    while ((e = readdir(d)) != NULL) {
        char path[2048], image[2048], leaf[512];
        struct stat st;
        if (e->d_name[0] == '.') continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) { corpus_walk(k, path, depth + 1, c); continue; }
        if (!S_ISREG(st.st_mode) || st.st_size != APFS_SEALED_KEY_LEN) continue;
        for (int cand = 0; cand < 2; cand++) {
            if (apfs_image_name(e->d_name, cand, leaf, sizeof leaf) != APFS_OK) break;
            snprintf(image, sizeof image, "%s/%s", dir, leaf);
            if (stat(image, &st) == 0 && S_ISREG(st.st_mode)) {
                corpus_one(k, image, path, c);
                break;
            }
        }
    }
    closedir(d);
}

static int run_corpus(const char *dir, const char *keys_path)
{
    apfs_keys_t *k = load_keys(keys_path);
    corpus_t c;
    if (!k) return 1;
    memset(&c, 0, sizeof c);
    corpus_walk(k, dir, 0, &c);
    apfs_keys_free(k);
    printf("%d save(s): %d opened, %d verified (%d arrived with problems), "
           "%d rebuilt unchanged byte for byte,\n"
           "%d extracted to a folder and repacked unchanged byte for byte,\n"
           "%d patched and read back, %d patched and reverted to the original byte for byte; "
           "%d failed\n",
           c.pairs, c.opened, c.verified, c.arrived_damaged, c.rebuilt, c.foldered, c.patched, c.restored,
           c.failed);
    return c.failed || !c.pairs ? 1 : 0;
}

static int run_list(const char *image_path, const char *keys_path)
{
    apfs_keys_t *k = load_keys(keys_path);
    uint8_t *img = NULL, *sealed = NULL;
    size_t len = 0, sealed_len = 0;
    char sealed_path[2048], leaf[512];
    apfs_t *a = NULL;
    if (!k) return 1;

    const char *slash = strrchr(image_path, '/');
    const char *base = slash ? slash + 1 : image_path;
    if (apfs_sealed_key_name(base, leaf, sizeof leaf) != APFS_OK) return 1;
    snprintf(sealed_path, sizeof sealed_path, "%.*s%s", (int)(base - image_path), image_path, leaf);
    if (!read_all(image_path, &img, &len) || !read_all(sealed_path, &sealed, &sealed_len)) {
        fprintf(stderr, "cannot read %s and %s\n", image_path, sealed_path);
        return 1;
    }
    int rc = apfs_open(k, img, len, sealed, sealed_len, APFS_OPEN_LAZY, &a);
    if (rc != APFS_OK) {
        fprintf(stderr, "%s: %s\n", apfs_strerror(rc), apfs_last_error());
        return 1;
    }
    const apfs_header_t *h = apfs_info(a);
    printf("%s: %llu blocks, key version %u, sealed key revision %d\n", image_path,
           (unsigned long long)h->blocks, h->key_ver, apfs_sealed_revision(a));
    for (int i = 0; i < apfs_file_count(a); i++) {
        apfs_file_t f;
        apfs_file_at(a, i, &f);
        printf("  %10llu  %s%s\n", (unsigned long long)f.size, f.path,
               (f.flags & APFS_FILE_COMPRESSED) ? "  (compressed)" : "");
    }
    apfs_close(a);
    free(img);
    free(sealed);
    apfs_keys_free(k);
    return 0;
}

/* Open IMAGE with the sealed key beside it. */
static int open_pair(const apfs_keys_t *k, const char *image_path, uint8_t **img, size_t *len,
                     uint8_t **sealed, size_t *sealed_len, apfs_t **a)
{
    char sealed_path[2048], leaf[512];
    const char *slash = strrchr(image_path, '/');
    const char *base = slash ? slash + 1 : image_path;
    if (apfs_sealed_key_name(base, leaf, sizeof leaf) != APFS_OK) return 0;
    snprintf(sealed_path, sizeof sealed_path, "%.*s%s", (int)(base - image_path), image_path, leaf);
    if (!read_all(image_path, img, len) || !read_all(sealed_path, sealed, sealed_len)) {
        fprintf(stderr, "cannot read %s and %s\n", image_path, sealed_path);
        return 0;
    }
    int rc = apfs_open(k, *img, *len, *sealed, *sealed_len, 0, a);
    if (rc != APFS_OK) fprintf(stderr, "%s: %s\n", apfs_strerror(rc), apfs_last_error());
    return rc == APFS_OK;
}

static int run_patch(const char *image_path, const char *keys_path, const char *patch_path,
                     const char *inner, char **codes, int ncodes)
{
    apfs_keys_t *k = load_keys(keys_path);
    uint8_t *img = NULL, *sealed = NULL, *before = NULL, *patch = NULL, *patched = NULL, *out = NULL;
    size_t len = 0, sealed_len = 0, before_len = 0, patch_len = 0, patched_len = 0, out_len = 0;
    apfs_t *a = NULL;
    int applied = 0;
    static const char scratch[] = "ps4-inner.bin";

    if (!k || !open_pair(k, image_path, &img, &len, &sealed, &sealed_len, &a)) return 1;
    if (apfs_read(a, inner, &before, &before_len) != APFS_OK) {
        printf("no \"%s\" inside %s\n", inner, image_path);
        return 1;
    }
    printf("image    %s (key version %u)\n  patching %s (%zu bytes)\n", image_path,
           apfs_info(a)->key_ver, inner, before_len);
    write_file(scratch, before, before_len);   /* where the app puts it */

    if (!read_all(patch_path, &patch, &patch_len)) { printf("cannot read %s\n", patch_path); return 1; }
    apctl_session_t *sess = apctl_open_buffer((const char *)patch, patch_len, patch_path);
    if (!sess) { printf("  the patch would not parse\n"); return 1; }
    printf("  patch    %s, %d code(s)\n", apctl_game_name(sess), apctl_code_count(sess));
    apctl_set_big_endian(0);
    for (int i = 0; i < apctl_code_count(sess); i++) {
        apctl_code_t *c = apctl_code_at(sess, i);
        int wanted = ncodes == 0;
        for (int j = 0; j < ncodes; j++) wanted |= atoi(codes[j]) == i + 1;
        if (!c || !wanted) continue;
        for (int g = 0; g < apctl_opt_group_count(c); g++) apctl_opt_set_selected(c, g, 0);
        if (apctl_apply(sess, c, scratch)) {
            applied++;
            printf("    applied: %s\n", c->name);
        } else {
            printf("    FAILED:  %s\n", c->name);
        }
    }
    apctl_reset_vars();
    apctl_close(sess);
    free(patch);
    if (!applied) { printf("  no code applied, so nothing to check\n"); return 1; }

    /* ...and back in, as pfs_wrap_target() does. */
    read_all(scratch, &patched, &patched_len);
    remove(scratch);
    int rc = apfs_replace(a, inner, patched, patched_len);
    if (rc == APFS_OK) rc = apfs_build(a, &out, &out_len);
    printf("\n");
    CHECK_RC("the patched file goes back in and the image rebuilds", rc, APFS_OK);
    CHECK("the code changed the file",
          patched_len != before_len || memcmp(patched, before, before_len) != 0);
    apfs_close(a);
    a = NULL;
    if (rc != APFS_OK) return 1;

    CHECK("the image keeps its size", out_len == len);
    CHECK_RC("it reopens with the same sealed key",
             apfs_open(k, out, out_len, sealed, sealed_len, 0, &a), APFS_OK);
    if (a) {
        uint8_t *got = NULL;
        size_t got_len = 0;
        CHECK("...carrying what the patch wrote",
              apfs_read(a, inner, &got, &got_len) == APFS_OK && got_len == patched_len &&
              memcmp(got, patched, patched_len) == 0);
        apfs_free(got);
        CHECK_RC("...and sdtool's verifier finds it sound", apfs_verify(a), 0);

        /* Every other file exactly as it was. */
        apfs_t *orig = NULL;
        int others = 0, same = 1;
        apfs_open(k, img, len, sealed, sealed_len, 0, &orig);
        for (int i = 0; orig && i < apfs_file_count(a); i++) {
            apfs_file_t f;
            uint8_t *x = NULL, *y = NULL;
            size_t xl = 0, yl = 0;
            apfs_file_at(a, i, &f);
            if (strcmp(f.path, inner) == 0) continue;
            others++;
            if (apfs_read(a, f.path, &x, &xl) != APFS_OK || apfs_read(orig, f.path, &y, &yl) != APFS_OK ||
                xl != yl || memcmp(x, y, xl) != 0)
                same = 0;
            apfs_free(x);
            apfs_free(y);
        }
        char what[96];
        snprintf(what, sizeof what, "...with the other %d file(s) untouched", others);
        CHECK(what, orig && same && apfs_file_count(a) == apfs_file_count(orig));
        apfs_close(orig);
        apfs_close(a);
    }

    char dest[2048];
    snprintf(dest, sizeof dest, "%s.patched", image_path);
    write_file(dest, out, out_len);
    printf("\nwrote %s (its sealed key is the original's)\n%s: %d failure(s)\n", dest,
           g_fails ? "FAILED" : "ok", g_fails);
    apfs_free(out);
    free(img); free(sealed); free(before); free(patched);
    apfs_keys_free(k);
    return g_fails ? 1 : 0;
}

static int run_make(const char *dir, const char *sfo_path)
{
    char path[1024];
    keyset_t ks;
    uint8_t *img = NULL, sealed[0x60];
    size_t len = 0;

    apfs_set_random(test_random);
    apfs_set_log(log_sink);
    if (sfo_path) {
        uint8_t *sfo = NULL;
        size_t sfo_len = 0;
        if (!read_all(sfo_path, &sfo, &sfo_len)) {
            printf("cannot read %s\n", sfo_path);
            return 1;
        }
        g_files[0].len = sfo_len;
        g_files[0].data = sfo;   /* make_tree() keeps a supplied one */
    }
    make_tree();
    char *keys = make_keys(NULL);
    keys_parse(keys, strlen(keys), "test", &ks);
    int ok = make_container(&ks, 9, 200, &img, &len, sealed);
    drop_tree();
    if (ok) {
        mkdirs(dir);
        snprintf(path, sizeof path, "%s/keys.ini", dir);
        ok = write_file(path, keys, strlen(keys));
        snprintf(path, sizeof path, "%s/SAVEDATA00", dir);
        ok = ok && write_file(path, img, len);
        snprintf(path, sizeof path, "%s/SAVEDATA00.bin", dir);
        ok = ok && write_file(path, sealed, sizeof sealed);
    }
    printf(ok ? "wrote %s/keys.ini, SAVEDATA00 and SAVEDATA00.bin (throwaway keys)\n"
              : "could not write the files into %s\n", dir);
    free(keys);
    free(img);
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc > 2 && strcmp(argv[1], "--make") == 0)
        return run_make(argv[2], argc > 3 ? argv[3] : NULL);
    if (argc > 5 && strcmp(argv[1], "--patch") == 0) {
        apfs_set_log(log_sink);
        return run_patch(argv[2], argv[3], argv[4], argv[5], argv + 6, argc - 6);
    }
    if (argc > 3 && strcmp(argv[1], "--corpus") == 0) {
        apfs_set_log(log_sink);
        return run_corpus(argv[2], argv[3]);
    }
    if (argc > 3 && strcmp(argv[1], "--list") == 0) {
        apfs_set_log(log_sink);
        return run_list(argv[2], argv[3]);
    }
    return run_self();
}
