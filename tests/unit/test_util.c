/* test_util.c - string conversion, glob matching, byte buffer, SipHash. */
#include <limits.h>
#include <stdint.h>

#include "buf.h"
#include "siphash.h"
#include "test.h"
#include "util.h"

static int s2ll(const char *s, long long *v) { return string2ll(s, strlen(s), v); }

static void test_string2ll(void) {
    long long v = 0;
    CHECK(s2ll("0", &v) && v == 0);
    CHECK(s2ll("123", &v) && v == 123);
    CHECK(s2ll("-42", &v) && v == -42);
    CHECK(s2ll("9223372036854775807", &v) && v == LLONG_MAX);
    CHECK(s2ll("-9223372036854775808", &v) && v == LLONG_MIN);
    CHECK(!s2ll("9223372036854775808", &v));
    CHECK(!s2ll("-9223372036854775809", &v));
    CHECK(!s2ll("", &v));
    CHECK(!s2ll("-", &v));
    CHECK(!s2ll("-0", &v));
    CHECK(!s2ll("007", &v));
    CHECK(!s2ll(" 1", &v));
    CHECK(!s2ll("+1", &v));
    CHECK(!s2ll("1.5", &v));
    CHECK(!s2ll("12a", &v));
}

static void test_ll2string(void) {
    char buf[32];
    CHECK(ll2string(buf, sizeof(buf), 0) == 1 && strcmp(buf, "0") == 0);
    CHECK(ll2string(buf, sizeof(buf), LLONG_MIN) == 20);
    CHECK(strcmp(buf, "-9223372036854775808") == 0);
}

static int gm(const char *p, const char *s) { return glob_match(p, strlen(p), s, strlen(s), 0); }

static void test_glob(void) {
    CHECK(gm("*", ""));
    CHECK(gm("*", "anything"));
    CHECK(gm("h?llo", "hello"));
    CHECK(gm("h?llo", "hallo"));
    CHECK(!gm("h?llo", "hllo"));
    CHECK(gm("h*llo", "hllo"));
    CHECK(gm("h*llo", "heeeello"));
    CHECK(gm("h[ae]llo", "hello"));
    CHECK(!gm("h[ae]llo", "hillo"));
    CHECK(gm("h[^e]llo", "hallo"));
    CHECK(!gm("h[^e]llo", "hello"));
    CHECK(gm("h[a-b]llo", "hbllo"));
    CHECK(!gm("h[a-b]llo", "hcllo"));
    CHECK(gm("user:*:name", "user:42:name"));
    CHECK(!gm("user:*:name", "user:42:email"));
    CHECK(gm("a\\*b", "a*b"));
    CHECK(!gm("a\\*b", "axb"));
    CHECK(gm("*a*b*c*", "xxaxxbxxcxx"));
    CHECK(!gm("*a*b*c*", "xxaxxcxxbxx"));
    CHECK(glob_match("HELLO", 5, "hello", 5, 1));
    CHECK(!glob_match("HELLO", 5, "hello", 5, 0));

    /* Pathological pattern: must finish quickly (no exponential backtracking). */
    char str[200], pat[200];
    memset(str, 'a', sizeof(str) - 1);
    str[sizeof(str) - 1] = '\0';
    strcpy(pat, "*a*a*a*a*a*a*a*a*a*a*a*a*a*a*a*a*a*a*a*a*b");
    CHECK(!gm(pat, str));
}

static void test_buf(void) {
    buf_t b;
    buf_init(&b);
    buf_appendstr(&b, "hello ");
    buf_appendf(&b, "%s %d", "world", 42);
    CHECK_MEM(buf_rptr(&b), buf_rlen(&b), "hello world 42");
    buf_consume(&b, 6);
    CHECK_MEM(buf_rptr(&b), buf_rlen(&b), "world 42");
    /* Growing after a consume keeps the unread bytes intact. */
    char big[5000];
    memset(big, 'x', sizeof(big));
    buf_append(&b, big, sizeof(big));
    CHECK(buf_rlen(&b) == 8 + sizeof(big));
    CHECK(memcmp(buf_rptr(&b), "world 42x", 9) == 0);
    buf_consume(&b, buf_rlen(&b));
    CHECK(b.len == 0 && b.pos == 0);
    /* A long formatted string takes the slow path. */
    buf_appendf(&b, "%0300d", 7);
    CHECK(buf_rlen(&b) == 300 && buf_rptr(&b)[299] == '7');
    buf_free(&b);
}

static void test_siphash_vectors(void) {
    /* Reference vectors from the SipHash paper: key = 00 01 .. 0f, message =
     * the first n bytes of 00 01 02 ... */
    uint8_t key[16], msg[16];
    for (int i = 0; i < 16; i++) key[i] = msg[i] = (uint8_t)i;
    CHECK(siphash24(msg, 0, key) == 0x726fdb47dd0e0e31ULL);
    CHECK(siphash24(msg, 1, key) == 0x74f839c593dc67fdULL);
    CHECK(siphash24(msg, 15, key) == 0xa129ca6149be45e5ULL);
    /* Different keys give different hashes. */
    uint8_t key2[16] = {1};
    CHECK(siphash13("abc", 3, key) != siphash13("abc", 3, key2));
}

void run_util_tests(void) {
    RUN(test_string2ll);
    RUN(test_ll2string);
    RUN(test_glob);
    RUN(test_buf);
    RUN(test_siphash_vectors);
}
