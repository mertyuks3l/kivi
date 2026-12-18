/* resp.c - RESP2 parsing and reply encoding.
 *
 * The parser is zero-copy and restartable: it never allocates for argument
 * data, and if a command is only partly received it reports RESP_INCOMPLETE
 * without consuming anything, so the caller simply retries when more bytes
 * arrive. Header lines are tiny, so re-scanning them is cheap, and bulk
 * payloads are skipped by length rather than scanned. */
#include "resp.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "mem.h"

#define HEADER_SCAN_LIMIT 32 /* longest valid "$<len>\r\n" / "*<n>\r\n" line */

static void cmd_push(resp_cmd_t *cmd, const char *p, size_t n) {
    if (cmd->argc == cmd->cap) {
        cmd->cap = cmd->cap ? cmd->cap * 2 : 8;
        cmd->argv = xrealloc(cmd->argv, cmd->cap * sizeof(slice_t));
    }
    cmd->argv[cmd->argc++] = (slice_t){p, n};
}

void resp_cmd_free(resp_cmd_t *cmd) {
    xfree(cmd->argv);
    cmd->argv = NULL;
    cmd->argc = cmd->cap = 0;
}

/* Parse the integer on a header line starting at buf[pos] (after the type
 * byte). Sets *next to the byte after "\r\n". Returns RESP_OK/INCOMPLETE/ERR. */
static resp_status_t parse_header_int(const char *buf, size_t len, size_t pos, long long *val,
                                      size_t *next) {
    size_t avail = len - pos;
    size_t scan = avail < HEADER_SCAN_LIMIT ? avail : HEADER_SCAN_LIMIT;
    const char *cr = memchr(buf + pos, '\r', scan);
    if (!cr) return avail < HEADER_SCAN_LIMIT ? RESP_INCOMPLETE : RESP_ERR;
    size_t crpos = (size_t)(cr - buf);
    if (crpos + 1 >= len) return RESP_INCOMPLETE;
    if (buf[crpos + 1] != '\n') return RESP_ERR;
    if (!string2ll(buf + pos, crpos - pos, val)) return RESP_ERR;
    *next = crpos + 2;
    return RESP_OK;
}

static resp_status_t parse_inline(const char *buf, size_t len, resp_cmd_t *cmd, size_t *consumed,
                                  const char **err) {
    const char *nl = memchr(buf, '\n', len);
    if (!nl) {
        if (len > RESP_MAX_INLINE) {
            *err = "Protocol error: too big inline request";
            return RESP_ERR;
        }
        return RESP_INCOMPLETE;
    }
    size_t end = (size_t)(nl - buf);
    *consumed = end + 1;
    if (end > 0 && buf[end - 1] == '\r') end--;
    size_t i = 0;
    while (i < end) {
        while (i < end && (buf[i] == ' ' || buf[i] == '\t')) i++;
        size_t start = i;
        while (i < end && buf[i] != ' ' && buf[i] != '\t') i++;
        if (i > start) cmd_push(cmd, buf + start, i - start);
    }
    return RESP_OK;
}

resp_status_t resp_parse(const char *buf, size_t len, resp_cmd_t *cmd, size_t *consumed,
                         const char **err) {
    cmd->argc = 0;
    *err = NULL;
    if (len == 0) return RESP_INCOMPLETE;
    if (buf[0] != '*') return parse_inline(buf, len, cmd, consumed, err);

    long long count;
    size_t pos;
    resp_status_t st = parse_header_int(buf, len, 1, &count, &pos);
    if (st == RESP_INCOMPLETE) return st;
    if (st == RESP_ERR || count > RESP_MAX_MULTIBULK) {
        *err = "Protocol error: invalid multibulk length";
        return RESP_ERR;
    }
    if (count <= 0) { /* "*0" and "*-1" are no-ops */
        *consumed = pos;
        return RESP_OK;
    }
    for (long long i = 0; i < count; i++) {
        if (pos >= len) goto incomplete;
        if (buf[pos] != '$') {
            *err = "Protocol error: expected '$'";
            return RESP_ERR;
        }
        long long blen;
        size_t data;
        st = parse_header_int(buf, len, pos + 1, &blen, &data);
        if (st == RESP_INCOMPLETE) goto incomplete;
        if (st == RESP_ERR || blen < 0 || blen > (long long)RESP_MAX_BULK_LEN) {
            *err = "Protocol error: invalid bulk length";
            return RESP_ERR;
        }
        size_t n = (size_t)blen;
        if (len - data < n + 2) goto incomplete;
        if (buf[data + n] != '\r' || buf[data + n + 1] != '\n') {
            *err = "Protocol error: bulk string not terminated by CRLF";
            return RESP_ERR;
        }
        cmd_push(cmd, buf + data, n);
        pos = data + n + 2;
    }
    *consumed = pos;
    return RESP_OK;

incomplete:
    cmd->argc = 0;
    return RESP_INCOMPLETE;
}

void resp_simple(buf_t *b, const char *s) {
    buf_append(b, "+", 1);
    buf_appendstr(b, s);
    buf_append(b, "\r\n", 2);
}

void resp_error(buf_t *b, const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    /* An error is a single line: never let user input break the framing. */
    for (char *p = msg; *p; p++)
        if (*p == '\r' || *p == '\n') *p = ' ';
    buf_append(b, "-", 1);
    buf_appendstr(b, msg);
    buf_append(b, "\r\n", 2);
}

void resp_int(buf_t *b, long long v) { buf_appendf(b, ":%lld\r\n", v); }

void resp_bulk(buf_t *b, const char *p, size_t n) {
    buf_appendf(b, "$%zu\r\n", n);
    buf_append(b, p, n);
    buf_append(b, "\r\n", 2);
}

void resp_bulk_str(buf_t *b, const char *s) { resp_bulk(b, s, strlen(s)); }

void resp_null(buf_t *b) { buf_append(b, "$-1\r\n", 5); }

void resp_array(buf_t *b, size_t n) { buf_appendf(b, "*%zu\r\n", n); }

void resp_null_array(buf_t *b) { buf_append(b, "*-1\r\n", 5); }

void resp_encode_command(buf_t *b, size_t argc, const slice_t *argv) {
    resp_array(b, argc);
    for (size_t i = 0; i < argc; i++) resp_bulk(b, argv[i].ptr, argv[i].len);
}
