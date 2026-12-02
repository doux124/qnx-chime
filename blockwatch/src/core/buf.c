/* SPDX-License-Identifier: Apache-2.0 */
#include "bw/buf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void bw_buf_init(bw_buf *b) { memset(b, 0, sizeof *b); }

void bw_buf_free(bw_buf *b)
{
    free(b->data);
    memset(b, 0, sizeof *b);
}

void bw_buf_reset(bw_buf *b)
{
    b->len = 0;
    if (b->data) b->data[0] = '\0';
}

static int reserve(bw_buf *b, size_t extra)
{
    if (b->oom) return -1;
    size_t need = b->len + extra + 1;
    if (need <= b->cap) return 0;
    size_t nc = b->cap ? b->cap : 256;
    while (nc < need) nc *= 2;
    char *nd = realloc(b->data, nc);
    if (!nd) {
        b->oom = 1;
        return -1;
    }
    b->data = nd;
    b->cap = nc;
    return 0;
}

void bw_buf_puts(bw_buf *b, const char *s)
{
    size_t n = strlen(s);
    if (reserve(b, n)) return;
    memcpy(b->data + b->len, s, n + 1);
    b->len += n;
}

void bw_buf_putc(bw_buf *b, char c)
{
    if (reserve(b, 1)) return;
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
}

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
#endif
void bw_buf_vprintf(bw_buf *b, const char *fmt, va_list ap)
{
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    if (n < 0 || reserve(b, (size_t)n)) return;
    vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap);
    b->len += (size_t)n;
}
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

void bw_buf_printf(bw_buf *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    bw_buf_vprintf(b, fmt, ap);
    va_end(ap);
}

void bw_buf_json_str(bw_buf *b, const char *s)
{
    bw_buf_putc(b, '"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
        case '"':  bw_buf_puts(b, "\\\""); break;
        case '\\': bw_buf_puts(b, "\\\\"); break;
        case '\n': bw_buf_puts(b, "\\n"); break;
        case '\r': bw_buf_puts(b, "\\r"); break;
        case '\t': bw_buf_puts(b, "\\t"); break;
        default:
            if (*p < 0x20) bw_buf_printf(b, "\\u%04x", *p);
            else bw_buf_putc(b, (char)*p);
        }
    }
    bw_buf_putc(b, '"');
}

void bw_buf_dot_str(bw_buf *b, const char *s)
{
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') bw_buf_putc(b, '\\');
        if (*s == '\n') {
            bw_buf_puts(b, "\\n");
            continue;
        }
        bw_buf_putc(b, *s);
    }
}

char *bw_buf_take(bw_buf *b, size_t *len)
{
    if (reserve(b, 0)) return NULL;
    char *d = b->data;
    if (len) *len = b->len;
    memset(b, 0, sizeof *b);
    return d;
}
