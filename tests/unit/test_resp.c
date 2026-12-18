/* test_resp.c - protocol parser and encoders. */
#include "buf.h"
#include "resp.h"
#include "test.h"

static resp_status_t parse(const char *s, size_t len, resp_cmd_t *cmd, size_t *consumed) {
    const char *err;
    return resp_parse(s, len, cmd, consumed, &err);
}

static void test_multibulk(void) {
    resp_cmd_t cmd = {0};
    const char *in = "*3\r\n$3\r\nSET\r\n$3\r\nkey\r\n$5\r\nvalue\r\n";
    size_t consumed = 0;
    CHECK(parse(in, strlen(in), &cmd, &consumed) == RESP_OK);
    CHECK(consumed == strlen(in));
    CHECK(cmd.argc == 3);
    CHECK_MEM(cmd.argv[0].ptr, cmd.argv[0].len, "SET");
    CHECK_MEM(cmd.argv[2].ptr, cmd.argv[2].len, "value");
    resp_cmd_free(&cmd);
}

static void test_every_split_point(void) {
    /* A command cut at any byte must be INCOMPLETE, never an error. */
    resp_cmd_t cmd = {0};
    const char *in = "*2\r\n$4\r\nECHO\r\n$12\r\nhello\r\nworld\r\n";
    size_t len = strlen(in), consumed;
    int ok = 1;
    for (size_t cut = 0; cut < len; cut++)
        if (parse(in, cut, &cmd, &consumed) != RESP_INCOMPLETE) ok = 0;
    CHECK(ok);
    CHECK(parse(in, len, &cmd, &consumed) == RESP_OK);
    CHECK(cmd.argc == 2);
    CHECK_MEM(cmd.argv[1].ptr, cmd.argv[1].len, "hello\r\nworld"); /* binary safe */
    resp_cmd_free(&cmd);
}

static void test_pipelined(void) {
    resp_cmd_t cmd = {0};
    const char *in = "*1\r\n$4\r\nPING\r\n*2\r\n$3\r\nGET\r\n$1\r\nk\r\n";
    size_t consumed;
    CHECK(parse(in, strlen(in), &cmd, &consumed) == RESP_OK);
    CHECK(cmd.argc == 1 && consumed == 14);
    CHECK(parse(in + consumed, strlen(in) - consumed, &cmd, &consumed) == RESP_OK);
    CHECK(cmd.argc == 2);
    CHECK_MEM(cmd.argv[1].ptr, cmd.argv[1].len, "k");
    resp_cmd_free(&cmd);
}

static void test_inline(void) {
    resp_cmd_t cmd = {0};
    size_t consumed;
    const char *in = "  set   foo\tbar \r\n";
    CHECK(parse(in, strlen(in), &cmd, &consumed) == RESP_OK);
    CHECK(consumed == strlen(in));
    CHECK(cmd.argc == 3);
    CHECK_MEM(cmd.argv[0].ptr, cmd.argv[0].len, "set");
    CHECK_MEM(cmd.argv[2].ptr, cmd.argv[2].len, "bar");
    CHECK(parse("PING", 4, &cmd, &consumed) == RESP_INCOMPLETE);
    CHECK(parse("\r\n", 2, &cmd, &consumed) == RESP_OK && cmd.argc == 0);
    CHECK(parse("PING\n", 5, &cmd, &consumed) == RESP_OK && cmd.argc == 1);
    resp_cmd_free(&cmd);
}

static void test_errors(void) {
    resp_cmd_t cmd = {0};
    size_t consumed;
    const char *err = NULL;
    CHECK(resp_parse("*x\r\n", 4, &cmd, &consumed, &err) == RESP_ERR && err != NULL);
    CHECK(resp_parse("*1\r\n+OK\r\n", 9, &cmd, &consumed, &err) == RESP_ERR);
    CHECK(resp_parse("*1\r\n$-5\r\n", 9, &cmd, &consumed, &err) == RESP_ERR);
    CHECK(resp_parse("*1\r\n$3\r\nabcXY", 13, &cmd, &consumed, &err) == RESP_ERR);
    CHECK(resp_parse("*99999999\r\n", 11, &cmd, &consumed, &err) == RESP_ERR);
    CHECK(resp_parse("*1\r\n$999999999999\r\n", 20, &cmd, &consumed, &err) == RESP_ERR);
    /* A header line that never ends is rejected instead of buffering forever. */
    char junk[100];
    memset(junk, '9', sizeof(junk));
    junk[0] = '*';
    CHECK(resp_parse(junk, sizeof(junk), &cmd, &consumed, &err) == RESP_ERR);
    /* A huge declared count with little data does not preallocate. */
    CHECK(resp_parse("*1000000\r\n$1\r\na\r\n", 17, &cmd, &consumed, &err) == RESP_INCOMPLETE);
    CHECK(cmd.cap < 1000);
    /* *0 is a no-op. */
    CHECK(resp_parse("*0\r\n", 4, &cmd, &consumed, &err) == RESP_OK && cmd.argc == 0);
    CHECK(consumed == 4);
    resp_cmd_free(&cmd);
}

static void test_encoders(void) {
    buf_t b;
    buf_init(&b);
    resp_simple(&b, "OK");
    resp_int(&b, -7);
    resp_bulk(&b, "hi", 2);
    resp_null(&b);
    resp_array(&b, 2);
    resp_error(&b, "ERR bad %s", "thing\r\nwith newline");
    const char *want = "+OK\r\n:-7\r\n$2\r\nhi\r\n$-1\r\n*2\r\n-ERR bad thing  with newline\r\n";
    CHECK(b.len == strlen(want) && memcmp(b.data, want, b.len) == 0);
    buf_free(&b);
}

static void test_roundtrip(void) {
    buf_t b;
    buf_init(&b);
    slice_t argv[3] = {SLICE_LIT("RPUSH"), SLICE_LIT("list"), {"\0\1\2", 3}};
    resp_encode_command(&b, 3, argv);
    resp_cmd_t cmd = {0};
    size_t consumed;
    CHECK(parse(b.data, b.len, &cmd, &consumed) == RESP_OK);
    CHECK(consumed == b.len && cmd.argc == 3);
    CHECK(cmd.argv[2].len == 3 && memcmp(cmd.argv[2].ptr, "\0\1\2", 3) == 0);
    resp_cmd_free(&cmd);
    buf_free(&b);
}

void run_resp_tests(void) {
    RUN(test_multibulk);
    RUN(test_every_split_point);
    RUN(test_pipelined);
    RUN(test_inline);
    RUN(test_errors);
    RUN(test_encoders);
    RUN(test_roundtrip);
}
