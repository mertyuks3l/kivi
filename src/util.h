/* util.h - small helpers shared across modules. */
#ifndef KIVI_UTIL_H
#define KIVI_UTIL_H

#include <stddef.h>
#include <stdint.h>

/* A non-owning view of a binary-safe string. */
typedef struct {
    const char *ptr;
    size_t len;
} slice_t;

#define SLICE_LIT(s) ((slice_t){(s), sizeof(s) - 1})

/* Wall-clock time in milliseconds / microseconds since the epoch. */
int64_t mstime(void);
int64_t ustime(void);

/* Strict string -> long long: no spaces, no '+', no leading zeros, no overflow.
 * Returns 1 on success, 0 otherwise. */
int string2ll(const char *s, size_t len, long long *out);

/* Write v in decimal into dst (needs 21 bytes). Returns the length. */
size_t ll2string(char *dst, size_t dstlen, long long v);

/* Glob-style match supporting * ? [abc] [^a] [a-z] and \ escapes.
 * Runs in O(len(pattern) * len(str)) worst case (no exponential blowup). */
int glob_match(const char *pat, size_t plen, const char *str, size_t slen, int nocase);

/* Case-insensitive comparison of a slice against a C string. */
int slice_eq_ci(slice_t a, const char *lit);

/* Format a byte count as e.g. "1.25M". */
void bytes_human(char *dst, size_t dstlen, size_t n);

#endif
