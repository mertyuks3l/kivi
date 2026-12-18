/* resp.h - RESP2 (REdis Serialization Protocol) parsing and reply encoding. */
#ifndef KIVI_RESP_H
#define KIVI_RESP_H

#include <stddef.h>

#include "buf.h"
#include "util.h"

#define RESP_MAX_BULK_LEN (512u * 1024 * 1024)
#define RESP_MAX_MULTIBULK (1024 * 1024)
#define RESP_MAX_INLINE (64 * 1024)

/* A parsed command. argv slices point into the caller's input buffer, so
 * they stay valid until those bytes are consumed. */
typedef struct {
    slice_t *argv;
    size_t argc;
    size_t cap;
} resp_cmd_t;

typedef enum { RESP_OK, RESP_INCOMPLETE, RESP_ERR } resp_status_t;

/* Parse one command (multibulk "*N\r\n$len\r\n..." or an inline line) from
 * buf. On RESP_OK, *consumed is the number of bytes the command used; argc may
 * be 0 for an empty command, which callers should skip. On RESP_ERR, *err
 * points to a static message. */
resp_status_t resp_parse(const char *buf, size_t len, resp_cmd_t *cmd, size_t *consumed,
                         const char **err);

void resp_cmd_free(resp_cmd_t *cmd);

/* Reply encoders. */
void resp_simple(buf_t *b, const char *s);
void resp_error(buf_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void resp_int(buf_t *b, long long v);
void resp_bulk(buf_t *b, const char *p, size_t n);
void resp_bulk_str(buf_t *b, const char *s);
void resp_null(buf_t *b);
void resp_array(buf_t *b, size_t n);
void resp_null_array(buf_t *b);

/* Encode a command as a RESP array of bulk strings (used by the AOF). */
void resp_encode_command(buf_t *b, size_t argc, const slice_t *argv);

#endif
