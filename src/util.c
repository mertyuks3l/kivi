/* util.c - small helpers shared across modules. */
#include "util.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>

int64_t ustime(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

int64_t mstime(void) { return ustime() / 1000; }

int string2ll(const char *s, size_t len, long long *out) {
    if (len == 0 || len > 20) return 0;
    size_t i = 0;
    int neg = 0;
    if (s[0] == '-') {
        neg = 1;
        i = 1;
        if (len == 1) return 0;
    }
    if (s[i] == '0') {
        /* Only "0" itself may start with a zero; "-0" and "007" are rejected. */
        if (len == 1) {
            *out = 0;
            return 1;
        }
        return 0;
    }
    unsigned long long v = 0;
    for (; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        unsigned d = (unsigned)(s[i] - '0');
        if (v > (ULLONG_MAX - d) / 10) return 0;
        v = v * 10 + d;
    }
    if (neg) {
        if (v > (unsigned long long)LLONG_MAX + 1) return 0;
        *out = v == (unsigned long long)LLONG_MAX + 1 ? LLONG_MIN : -(long long)v;
    } else {
        if (v > (unsigned long long)LLONG_MAX) return 0;
        *out = (long long)v;
    }
    return 1;
}

size_t ll2string(char *dst, size_t dstlen, long long v) {
    int n = snprintf(dst, dstlen, "%lld", v);
    return n < 0 ? 0 : (size_t)n;
}

static int fold(int c, int nocase) { return nocase ? tolower(c) : c; }

/* Try to match a single pattern element at pat[*pi] against c.
 * Advances *pi past the element. Returns 1 on match. */
static int match_one(const char *pat, size_t plen, size_t *pi, unsigned char c, int nocase) {
    size_t i = *pi;
    if (pat[i] == '?') {
        *pi = i + 1;
        return 1;
    }
    if (pat[i] == '[') {
        size_t j = i + 1;
        int negate = 0, matched = 0;
        if (j < plen && pat[j] == '^') {
            negate = 1;
            j++;
        }
        int first = 1;
        while (j < plen && (pat[j] != ']' || first)) {
            first = 0;
            if (pat[j] == '\\' && j + 1 < plen) {
                j++;
                if (fold(pat[j], nocase) == fold(c, nocase)) matched = 1;
                j++;
            } else if (j + 2 < plen && pat[j + 1] == '-' && pat[j + 2] != ']') {
                int lo = fold((unsigned char)pat[j], nocase);
                int hi = fold((unsigned char)pat[j + 2], nocase);
                if (lo > hi) {
                    int t = lo;
                    lo = hi;
                    hi = t;
                }
                int cc = fold(c, nocase);
                if (cc >= lo && cc <= hi) matched = 1;
                j += 3;
            } else {
                if (fold((unsigned char)pat[j], nocase) == fold(c, nocase)) matched = 1;
                j++;
            }
        }
        if (j >= plen) {
            /* Unterminated class: treat '[' as a literal. */
            *pi = i + 1;
            return c == '[';
        }
        *pi = j + 1; /* skip ']' */
        return negate ? !matched : matched;
    }
    if (pat[i] == '\\' && i + 1 < plen) {
        *pi = i + 2;
        return fold((unsigned char)pat[i + 1], nocase) == fold(c, nocase);
    }
    *pi = i + 1;
    return fold((unsigned char)pat[i], nocase) == fold(c, nocase);
}

int glob_match(const char *pat, size_t plen, const char *str, size_t slen, int nocase) {
    size_t p = 0, s = 0;
    size_t star_p = (size_t)-1, star_s = 0;
    while (s < slen) {
        if (p < plen && pat[p] == '*') {
            while (p < plen && pat[p] == '*') p++;
            if (p == plen) return 1;
            star_p = p;
            star_s = s;
            continue;
        }
        if (p < plen) {
            size_t np = p;
            if (match_one(pat, plen, &np, (unsigned char)str[s], nocase)) {
                p = np;
                s++;
                continue;
            }
        }
        /* Mismatch: let the last '*' swallow one more character. */
        if (star_p == (size_t)-1) return 0;
        p = star_p;
        s = ++star_s;
    }
    while (p < plen && pat[p] == '*') p++;
    return p == plen;
}

int slice_eq_ci(slice_t a, const char *lit) {
    size_t n = strlen(lit);
    return a.len == n && strncasecmp(a.ptr, lit, n) == 0;
}

void bytes_human(char *dst, size_t dstlen, size_t n) {
    const char *units = "BKMGT";
    double v = (double)n;
    int u = 0;
    while (v >= 1024 && u < 4) {
        v /= 1024;
        u++;
    }
    if (u == 0)
        snprintf(dst, dstlen, "%zuB", n);
    else
        snprintf(dst, dstlen, "%.2f%c", v, units[u]);
}
