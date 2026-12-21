/*
 * pfs_savedata - the PS4's own save data encryption, as buffers.
 *
 * A PS4 save exported with the system menu's copy to USB storage is not a
 * folder of files. It is two files per save slot, filed under
 * PS4/SAVEDATA/<user>/<title ID>/:
 *
 *   SAVEDATA00         the save itself: a whole PFS filesystem image, every
 *                      block of it AES-XTS encrypted and every block's HMAC
 *                      kept beside the pointer to it
 *   SAVEDATA00.bin     the 96-byte SEALED KEY: the image's master key,
 *                      encrypted and signed with a key of the console's
 *
 * The same pair taken straight off the console's hard drive names the image
 * sdimg_SAVEDATA00 instead; the contents are the same, and both are handled.
 *
 * Inside the image is what this repo has always called a PS4 save -- a folder
 * with sce_sys/param.sfo, and the game's own files beside it. Every patch in
 * the database addresses those inner files, so the image has to be opened, the
 * one file a code addresses lifted out, patched, put back, every hash above it
 * re-signed and the image re-encrypted. That is the same shape as the .PSV
 * container (psvcard.h), with a cipher on top.
 *
 * The work is done by sdtool (github.com/bucanero/pfs-sdtool), vendored beside
 * this file; this is the narrow face the front-ends see, in the same style as
 * the PSP's and PS3's layers: buffer in, buffer out, error codes, no stdio.
 *
 * KEYS. Nothing here works without them, and none ship with the app. They are
 * the PS4's own, read from a key file in the config.ini format of flatz's
 * pkg_pfs_tool -- the format sdtool reads -- which the person supplies:
 *
 *   sealed_key_enc_key_N, sealed_key_sign_key_N   open the sealed key (rev. N)
 *   sd_content_key_V                              decrypt an image (key ver. V)
 *   sd_auth_code_key                              rewrite the auth code (V >= 2)
 *   sd_hdr_sig_key                                re-sign the header (V > 2)
 *
 * Reading a save needs the first two; writing one back needs all four that
 * apply to it. apfs_need_keys() says which are missing before anything fails
 * half way.
 *
 * WHAT IS VERIFIED BEFORE ANYTHING IS TRUSTED. The sealed key's HMAC, and the
 * image header's HMAC under the keys derived from it -- so a wrong key file is
 * an error at open, never a buffer of noise that looks like a save. Every
 * block pointer and directory entry the walk follows is bounds-checked
 * against the image.
 *
 * WHAT A REBUILD CHANGES. Only what the new contents need: the file's own
 * blocks (more or fewer, from the free space), the block bitmap and address
 * table, every digest above them, the header hash, the auth code's two hash
 * slots (its IV and copy counter are kept), the bottom signature and the
 * plaintext backup header. The sealed key is untouched and stays valid, so the
 * .bin beside the image is not rewritten. Rebuilding with nothing changed
 * gives back the original image byte for byte.
 *
 * WHAT IT CANNOT DO. Grow the image: a file can only grow into blocks the
 * container already has free. PFSC-compressed files can be read (as stored)
 * but not rewritten.
 */
#ifndef APOLLO_PFS_SAVEDATA_H
#define APOLLO_PFS_SAVEDATA_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    APFS_OK              =  0,
    APFS_ERR_ARG         = -1,  /* a NULL or out-of-range argument               */
    APFS_ERR_FORMAT      = -2,  /* not a PFS image, or not a sealed key          */
    APFS_ERR_KEYS        = -3,  /* the key file lacks a key this save needs      */
    APFS_ERR_BADKEY      = -4,  /* the keys do not open it (or it is damaged)    */
    APFS_ERR_MISSING     = -5,  /* no file by that name in the image             */
    APFS_ERR_UNSUPPORTED = -6,  /* unsigned image, or a compressed file to write */
    APFS_ERR_MEMORY      = -7,
    APFS_ERR_FAILED      = -8   /* anything else; apfs_last_error() says what    */
};

#define APFS_SEALED_KEY_LEN 0x60
#define APFS_HEADER_LEN     0x5A0   /* enough of the image for apfs_header() */
#define APFS_PATH_MAX       4096

const char *apfs_strerror(int err);

/*
 * The last error sdtool itself reported, in words ("header hash does not
 * match: wrong content key for sd_key_ver 9, or a damaged image"). The codes
 * above say what kind of failure it was; this says which. Per thread.
 */
const char *apfs_last_error(void);

/*
 * Where sdtool's own messages go -- the files it updates, warnings about a
 * save made by another tool. Level 0 info, 1 verbose, 2 warning, 3 error.
 * NULL drops them (errors still reach apfs_last_error()).
 */
typedef void (*apfs_log_fn)(int level, const char *msg);
void apfs_set_log(apfs_log_fn fn);

/* ---- keys ------------------------------------------------------------- */

typedef struct apfs_keys apfs_keys_t;

/*
 * Parse a key file (pkg_pfs_tool's config.ini format; sdtool's keys.ini).
 * Unknown names, empty values and XXXX placeholders are ignored, so a full
 * pkg_pfs_tool config.ini works as is. APFS_ERR_KEYS when it holds none of the
 * keys this needs at all, which is what a wrong file looks like.
 */
int  apfs_keys_parse(const char *text, size_t len, apfs_keys_t **out);
void apfs_keys_free(apfs_keys_t *keys);

/* How many keys it holds, and a one-line summary for a settings screen:
 * "sealed key revisions 1-10, content key versions 1-9, auth code, header
 * signature". */
int  apfs_keys_count(const apfs_keys_t *keys);
void apfs_keys_describe(const apfs_keys_t *keys, char *out, size_t out_len);

/* ---- recognising one, without keys -------------------------------------- */

/* Is this a sealed key: 96 bytes, "pfsSKKey". */
int apfs_is_sealed_key(const uint8_t *data, size_t len);

/*
 * What block 0 of an image says, which is plaintext. `len` may be just the
 * first APFS_HEADER_LEN bytes, which is all a scanner needs to read.
 */
typedef struct {
    uint64_t blocks;        /* image size in blocks                       */
    uint32_t block_size;    /* 0x8000 on every console save               */
    uint32_t key_ver;       /* sd_key_ver: which content key, 1..9        */
    int      encrypted;
    int      is_signed;
} apfs_header_t;

int apfs_header(const uint8_t *image, size_t len, apfs_header_t *out);

/*
 * The sealed key's name for an image, and the image candidates for a sealed
 * key. The system menu's export names the image "<name>" and the key
 * "<name>.bin" -- as sdtool does -- and that is candidate 0; a copy taken off
 * the console's hard drive names the image "sdimg_<name>", candidate 1.
 * Leaf names only.
 *
 *   apfs_sealed_key_name("SAVEDATA00")       -> "SAVEDATA00.bin"
 *   apfs_sealed_key_name("sdimg_SAVEDATA00") -> "SAVEDATA00.bin"
 *   apfs_image_name("SAVEDATA00.bin", 0)     -> "SAVEDATA00"
 *   apfs_image_name("SAVEDATA00.bin", 1)     -> "sdimg_SAVEDATA00"
 *
 * APFS_ERR_ARG for a name that cannot be one (no ".bin", too long).
 */
int apfs_sealed_key_name(const char *image_leaf, char *out, size_t out_len);
int apfs_image_name(const char *sealed_leaf, int candidate, char *out, size_t out_len);

/*
 * Which keys this save needs that `keys` lacks, as text for the person
 * ("sd_content_key_9, sd_hdr_sig_key"). `for_writing` adds the ones only a
 * rebuild uses. APFS_OK when nothing is missing, APFS_ERR_KEYS otherwise.
 */
int apfs_need_keys(const apfs_keys_t *keys, const uint8_t *image, size_t image_len,
                   const uint8_t *sealed, size_t sealed_len, int for_writing,
                   char *missing, size_t missing_len);

/* ---- opening one -------------------------------------------------------- */

typedef struct apfs apfs_t;

/*
 * Open an image with its sealed key. Copies the image: the caller's buffer
 * can go once this returns.
 *
 * APFS_OPEN_LAZY decrypts blocks as they are read rather than all at once --
 * for reading param.sfo out of a large save during a scan. apfs_build()
 * finishes the job, so a lazy open can still be written back.
 */
#define APFS_OPEN_LAZY 1
int  apfs_open(const apfs_keys_t *keys, const uint8_t *image, size_t image_len,
               const uint8_t *sealed, size_t sealed_len, int flags, apfs_t **out);
void apfs_close(apfs_t *pfs);

/* What the header said, and the sealed key's revision. */
const apfs_header_t *apfs_info(const apfs_t *pfs);
int apfs_sealed_revision(const apfs_t *pfs);

/*
 * The files in it, sce_sys/ included, by path relative to the save's root
 * with '/' between components ("sce_sys/param.sfo", "SAVEDATA/memory.dat").
 * In the image's own order. `flags` has APFS_FILE_COMPRESSED for a PFSC file.
 */
#define APFS_FILE_COMPRESSED 0x1
typedef struct {
    const char *path;
    uint64_t    size;
    uint32_t    flags;
} apfs_file_t;

int apfs_file_count(const apfs_t *pfs);
int apfs_file_at(const apfs_t *pfs, int index, apfs_file_t *out);
int apfs_find(const apfs_t *pfs, const char *path);   /* index, or -1 */

/* A copy of one file. Free with apfs_free(). */
int apfs_read(apfs_t *pfs, const char *path, uint8_t **out, size_t *out_len);

/*
 * Replace one file's contents. The image must have the free blocks a larger
 * file needs (APFS_ERR_FAILED, "the files do not fit", otherwise). Nothing reaches
 * the caller until apfs_build().
 */
int apfs_replace(apfs_t *pfs, const char *path, const uint8_t *data, size_t len);

/*
 * The whole image, re-signed and re-encrypted. Free with apfs_free(). The
 * sealed key it was opened with stays valid for it.
 */
int apfs_build(apfs_t *pfs, uint8_t **out, size_t *out_len);

/* ---- a whole save at once, through a folder ------------------------------
 *
 * The two calls here are the exception to "no stdio": they go through a
 * directory on disk, because what they are for -- a decrypted save to edit by
 * hand, and putting one back -- is a folder. They are sdtool's own decrypt and
 * encrypt commands, so a folder written by one is exactly what the other
 * reads. The desktop app uses them; the web page has no folder to give.
 */

/*
 * Every file in the save, sce_sys/ included, written under `dir` (created if
 * needed; files already there are overwritten). PFSC-compressed files are
 * written as stored. APFS_ERR_FAILED, with the reason, when a file cannot be
 * written.
 */
int apfs_extract_dir(apfs_t *pfs, const char *dir);

/*
 * Make the save's files match `dir`: every file that differs is rewritten
 * (taking or returning blocks as its size needs), and files and folders only
 * in `dir` are added. Files only in the save are KEPT -- a folder holding
 * just the one file somebody edited is a valid input. Nothing reaches the
 * caller until apfs_build(), and the file list is up to date afterwards.
 *
 * The counts say what happened; `unchanged` files are left byte for byte, so
 * extracting and repacking with no edits rebuilds the original image.
 */
typedef struct {
    unsigned updated, unchanged, added;
} apfs_repack_stats_t;

int apfs_repack_dir(apfs_t *pfs, const char *dir, apfs_repack_stats_t *stats);

/*
 * Every check sdtool can make: header, auth code, signatures, every block's
 * HMAC, allocation. The number of problems found (0 = sound), or an APFS_ERR_.
 * Layout departures other tools' saves have and consoles accept are not
 * counted. Each problem is reported through the log.
 */
int apfs_verify(apfs_t *pfs);

void apfs_free(void *p);

/*
 * Random numbers, which only CREATING a container needs -- never patching
 * one, and this API does not create. sdtool's create path is still linked
 * (core/test_ps4.c builds synthetic saves with it), and the library has no
 * entropy source of its own, so the caller supplies one; without it creation
 * fails rather than using a weak one. Returns 1 on success.
 */
typedef int (*apfs_random_fn)(uint8_t *buf, size_t len);
void apfs_set_random(apfs_random_fn fn);

#ifdef __cplusplus
}
#endif

#endif
