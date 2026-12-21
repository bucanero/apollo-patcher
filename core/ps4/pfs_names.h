/*
 * pfs_names.h - keeps sdtool's external names out of everybody else's way.
 *
 * The files beside this one are sdtool (github.com/bucanero/pfs-sdtool),
 * vendored with as few changes as possible so that a later sync is a diff
 * rather than a port. sdtool is a program, and it names its helpers the way a
 * program can afford to: info(), warn(), err(), read_file(), hmac_sha256().
 * Linked into a library next to libapollo, a GUI and a C runtime -- where
 * err() and warn() already exist in the BSD and glibc libc -- those names are
 * a collision waiting for a link line to find it.
 *
 * So every vendored header includes this first, and the names are rewritten
 * at the preprocessor: the source stays upstream's, the symbols become
 * sdt_*. The log functions are function-like on purpose, because pfs.c also
 * has local arrays called `info` and those must stay what they are.
 */
#ifndef APOLLO_PFS_NAMES_H
#define APOLLO_PFS_NAMES_H

/* util.c */
#define info(...)    sdt_info(__VA_ARGS__)
#define verbose(...) sdt_verbose(__VA_ARGS__)
#define warn(...)    sdt_warn(__VA_ARGS__)
#define err(...)     sdt_err(__VA_ARGS__)
#define g_verbose    sdt_g_verbose
#define read_file    sdt_read_file
#define write_file   sdt_write_file
#define mkdirs       sdt_mkdirs
#define path_join    sdt_path_join
#define parse_hex    sdt_parse_hex
#define hex_str      sdt_hex_str
#define is_zero      sdt_is_zero

/* crypto.c */
#define crypto_init   sdt_crypto_init
#define crypto_random sdt_crypto_random
#define aes_cbc_cts   sdt_aes_cbc_cts
#define xts_init      sdt_xts_init
#define xts_free      sdt_xts_free
#define xts_sector    sdt_xts_sector
#define aes_cmac      sdt_aes_cmac
#define hmac_key_load sdt_hmac_key_load
#define hmac_key_free sdt_hmac_key_free
#define hmac_sha256_k sdt_hmac_sha256_k
#define hmac_sha256   sdt_hmac_sha256

/* keys.c, pfs.c */
#define keys_load     sdt_keys_load
#define keys_parse    sdt_keys_parse
#define sfo_get_u64   sdt_sfo_get_u64
#define sfo_set_u64   sdt_sfo_set_u64

#endif
