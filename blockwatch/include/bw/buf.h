/* SPDX-License-Identifier: Apache-2.0
 * buf.h: a tiny growable string buffer used by the emitters. */
#ifndef BW_BUF_H
#define BW_BUF_H

#include <stddef.h>
#include <stdarg.h>

typedef struct bw_buf {
    char  *data;
    size_t len;
    size_t cap;
    int    oom; /* sticky allocation-failure flag */
} bw_buf;

void bw_buf_init(bw_buf *b);
void bw_buf_free(bw_buf *b);
void bw_buf_reset(bw_buf *b);
void bw_buf_puts(bw_buf *b, const char *s);
void bw_buf_putc(bw_buf *b, char c);
void bw_buf_printf(bw_buf *b, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;
void bw_buf_vprintf(bw_buf *b, const char *fmt, va_list ap);
/* Appends s as a JSON string literal, quotes included. */
void bw_buf_json_str(bw_buf *b, const char *s);
/* Appends s escaped for a Graphviz double-quoted string, no quotes. */
void bw_buf_dot_str(bw_buf *b, const char *s);
/* Detaches the buffer; caller frees. Never NULL unless OOM. */
char *bw_buf_take(bw_buf *b, size_t *len);

#endif
