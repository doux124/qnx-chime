/* SPDX-License-Identifier: Apache-2.0
 * emit.h: render an engine state as text, JSON or Graphviz DOT. */
#ifndef BW_EMIT_H
#define BW_EMIT_H

#include "bw/analyze.h"
#include "bw/buf.h"

typedef enum bw_format {
    BW_FMT_TEXT = 0,
    BW_FMT_JSON,
    BW_FMT_DOT,
    BW_FMT_SENDDOT
} bw_format;

int  bw_format_parse(const char *s, bw_format *out);

/* Human report: header, findings (confirmed first), optional thread table. */
void bw_emit_text(bw_buf *b, const bw_engine *e, int verbose);
/* Machine-readable state for the viewer and the MCP server. */
void bw_emit_json(bw_buf *b, const bw_engine *e);
/* Thread-level wait-for graph, clustered by process. */
void bw_emit_dot(bw_buf *b, const bw_engine *e);
/* Cumulative process-level send graph, ranked by send-hierarchy level. */
void bw_emit_send_dot(bw_buf *b, const bw_engine *e);
/* One line per finding, for alert streams. */
void bw_emit_alert(bw_buf *b, const bw_engine *e, const bw_finding *f);
void bw_emit(bw_buf *b, const bw_engine *e, bw_format fmt, int verbose);

#endif
