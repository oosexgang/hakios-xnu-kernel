/*
 * The two functions of bsd/vfs/vfs_unicode.c the APFS reader calls for a volume whose names are compared without regard to
 * case, for names of ASCII only: the tests make no others there.
 */
#ifndef FAKEVFS_UNICODE_H
#define FAKEVFS_UNICODE_H
#include "../vfs.h"
int utf8_normalizeOptCaseFoldAndHash(const char *str, size_t str_len, bool case_sens,
    void (*hash_func)(void *buf, size_t buf_len, void *ctx), void *hash_ctx);
int utf8_normalizeOptCaseFoldAndCompare(const char *a, size_t a_len, const char *b, size_t b_len, bool case_sens, bool *are_equal);
#endif
