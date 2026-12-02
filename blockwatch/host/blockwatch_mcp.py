#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""
blockwatch_mcp: a Model Context Protocol server (stdio, standard library only)
that lets an AI coding assistant ask a QNX 8.0 target *why* it is stuck.

It reads Blockwatch's state, never changes the target:

  --ssh "ssh -p 2222 root@localhost"   live: cat /dev/blockwatch/json on the target
  --json state.json                    a saved JSON state
  --replay capture.bws                 run the host blockwatch on a capture

Tools exposed to the assistant:
  blockwatch_findings        confirmed deadlocks, inversions, send-hierarchy
                             violations and stuck clients, with fix advice
  blockwatch_explain_thread  what one thread waits on, the whole wait chain
  blockwatch_wait_graph      the current wait-for edges (optionally one pid)
  blockwatch_send_hierarchy  observed send graph, levels and violations
  qnx_pidin                  read-only pidin for one process (ssh mode only)

Also:  --http 8765  serves the local viewer (host/viewer.html) and
/state.json on 127.0.0.1, so a browser can watch the same state.
"""
import argparse
import http.server
import json
import os
import shlex
import subprocess
import sys

SERVER_NAME = "blockwatch"
SERVER_VERSION = "0.1.0"
DEFAULT_PROTOCOL = "2025-06-18"
HERE = os.path.dirname(os.path.abspath(__file__))


class Source:
    def __init__(self, args):
        self.args = args

    def state(self):
        a = self.args
        if a.json:
            with open(a.json, encoding="utf-8") as fp:
                return json.load(fp)
        if a.replay:
            out = subprocess.run(
                [a.blockwatch, "--replay", a.replay, "--format", "json"],
                capture_output=True, text=True, timeout=30)
            if not out.stdout.strip():
                raise RuntimeError("blockwatch produced no output: " + out.stderr.strip())
            return json.loads(out.stdout)
        if a.ssh:
            out = self.ssh(["cat", a.mount.rstrip("/") + "/json"])
            return json.loads(out)
        raise RuntimeError("no source configured (use --ssh, --json or --replay)")

    def ssh(self, argv):
        cmd = shlex.split(self.args.ssh) + [" ".join(shlex.quote(x) for x in argv)]
        out = subprocess.run(cmd, capture_output=True, text=True, timeout=10)
        if out.returncode != 0:
            raise RuntimeError("ssh failed (%d): %s" % (out.returncode, out.stderr.strip()))
        return out.stdout


# ---------------------------------------------------------------- formatting

def proc_names(st):
    return {p["pid"]: p["name"] for p in st.get("procs", [])}


def tlabel(st, pid, tid, names=None):
    names = names or proc_names(st)
    return "%s(%d)/%d" % (names.get(pid, "?"), pid, tid)


def fmt_findings(st, include_unconfirmed=False):
    fs = [f for f in st.get("findings", []) if include_unconfirmed or f.get("confirmed")]
    s = st.get("stats", {})
    head = ("Blockwatch sample #%s: %s processes, %s threads, %s blocked on a known owner, "
            "%s deadlocked.\n" % (st.get("sample"), s.get("procs"), s.get("threads"),
                                  s.get("blocked"), s.get("deadlocked")))
    if not fs:
        return head + "No confirmed findings: no deadlocks, priority inversions, " \
                      "send-hierarchy violations or stuck clients."
    parts = [head]
    for f in fs:
        parts.append("[%s] %s%s (seen in %s samples over %.1f s)\n%s\n%s" % (
            f["severity"], f["kind"], "" if f.get("confirmed") else " (unconfirmed)",
            f.get("seen"), f.get("age_ms", 0) / 1000.0, f["summary"], f["detail"].rstrip()))
    return "\n\n".join(parts)


def explain_thread(st, pid, tid):
    names = proc_names(st)
    threads = {(t["pid"], t["tid"]): t for t in st.get("threads", [])}
    edges = {}
    for e in st.get("edges", []):
        edges.setdefault(tuple(e["from"]), []).append(e)
    key = (pid, tid)
    if key not in threads:
        return ("%s is not blocked on a known owner and is not part of any finding "
                "(it is running, ready, or waiting on an event such as a pulse, "
                "a condvar or a timer)." % tlabel(st, pid, tid, names))
    lines = []
    seen = set()
    cur = key
    for _ in range(12):
        if cur in seen:
            lines.append("  ... back to %s: this is a cycle." % tlabel(st, *cur, names=names))
            break
        seen.add(cur)
        t = threads.get(cur)
        if t is None:
            lines.append("  %s (no details)" % tlabel(st, *cur, names=names))
            break
        on = t.get("on", {})
        desc = "%s prio %d (base %d) %s" % (tlabel(st, *cur, names=names), t["prio"],
                                           t["real_prio"], t["state"])
        if t["state"] in ("SEND", "REPLY"):
            desc += " on %s(%d) chid %d" % (names.get(on.get("pid"), "?"), on.get("pid", -1),
                                            on.get("chid", -1))
        elif t["state"] == "MUTEX":
            desc += " on mutex %s owned by %s" % (on.get("addr"), on.get("owner"))
        if t.get("deadlocked"):
            desc += "  [DEADLOCKED]"
        lines.append(("  -> " if lines else "     ") + desc)
        nxt = [e for e in edges.get(cur, []) if "to" in e]
        if not nxt:
            pidonly = [e for e in edges.get(cur, []) if "to_pid" in e]
            if pidonly:
                lines.append("  -> any thread of %s(%d) (no single handler identified)" % (
                    names.get(pidonly[0]["to_pid"], "?"), pidonly[0]["to_pid"]))
            break
        cur = tuple(nxt[0]["to"])
    rel = [f for f in st.get("findings", [])
           if [pid, tid] in f.get("members", []) or pid in f.get("pids", [])]
    out = "Wait chain:\n" + "\n".join(lines)
    if rel:
        out += "\n\nFindings involving it:\n" + "\n".join(
            "  [%s] %s" % (f["severity"], f["summary"]) for f in rel)
    return out


def wait_graph(st, pid=None):
    edges = st.get("edges", [])
    if pid is not None:
        edges = [e for e in edges if e["from"][0] == pid or e.get("to", [None])[0] == pid
                 or e.get("to_pid") == pid]
    names = proc_names(st)
    lines = []
    for e in edges:
        frm = tlabel(st, *e["from"], names=names)
        to = tlabel(st, *e["to"], names=names) if "to" in e else \
            "%s(%d)/any" % (names.get(e["to_pid"], "?"), e["to_pid"])
        lines.append("%s --%s--> %s%s" % (frm, e["kind"], to,
                                          "  [deadlocked]" if e.get("deadlocked") else ""))
    return "\n".join(lines) if lines else "No thread is blocked on a known owner."


def send_hierarchy(st):
    names = proc_names(st)
    levels = {}
    for p in st.get("procs", []):
        if p.get("level", -1) >= 0:
            levels.setdefault(p["level"], []).append("%s(%d)" % (p["name"], p["pid"]))
    out = ["Send hierarchy observed so far (level 0 = top; messages should only flow down):"]
    for lv in sorted(levels):
        out.append("  L%d: %s" % (lv, ", ".join(levels[lv])))
    out.append("Blocking sends observed:")
    for e in st.get("send_graph", []):
        out.append("  %s(%d) -> %s(%d): %d samples, last %d ms ago, client prio up to %d%s" % (
            names.get(e["from"], "?"), e["from"], names.get(e["to"], "?"), e["to"], e["count"],
            e["last_ago_ms"], e["max_prio"], "  VIOLATION (part of a cycle)" if e["violation"] else ""))
    return "\n".join(out)


# --------------------------------------------------------------------- tools

TOOLS = [
    {"name": "blockwatch_findings",
     "description": "Deadlocks, priority inversions, send-hierarchy violations and stuck clients "
                    "currently detected on the QNX target, each with the wait chain and a fix.",
     "inputSchema": {"type": "object", "properties": {
         "include_unconfirmed": {"type": "boolean",
                                 "description": "Also list findings not yet persistent."}}},
     "annotations": {"readOnlyHint": True}},
    {"name": "blockwatch_explain_thread",
     "description": "Explain what a QNX thread is waiting for, following the wait chain "
                    "(SEND/REPLY to servers, mutex owners, joins) to the thread that must act.",
     "inputSchema": {"type": "object", "required": ["pid", "tid"], "properties": {
         "pid": {"type": "integer"}, "tid": {"type": "integer"}}},
     "annotations": {"readOnlyHint": True}},
    {"name": "blockwatch_wait_graph",
     "description": "Current thread-level wait-for edges, optionally only those touching one pid.",
     "inputSchema": {"type": "object", "properties": {"pid": {"type": "integer"}}},
     "annotations": {"readOnlyHint": True}},
    {"name": "blockwatch_send_hierarchy",
     "description": "The process-level send graph observed so far, its levels, and cycles "
                    "(send-hierarchy violations, i.e. latent deadlocks).",
     "inputSchema": {"type": "object", "properties": {}},
     "annotations": {"readOnlyHint": True}},
    {"name": "qnx_pidin",
     "description": "Read-only `pidin` thread listing for one process on the target (ssh mode).",
     "inputSchema": {"type": "object", "required": ["pid"], "properties": {
         "pid": {"type": "integer"}}},
     "annotations": {"readOnlyHint": True}},
]


def call_tool(src, name, args):
    if name == "qnx_pidin":
        if not src.args.ssh:
            raise RuntimeError("qnx_pidin needs --ssh")
        pid = int(args["pid"])
        return src.ssh(["pidin", "-p", str(pid), "-F", "%a %b %N %h %p %J %B"])
    st = src.state()
    if name == "blockwatch_findings":
        return fmt_findings(st, bool(args.get("include_unconfirmed", False)))
    if name == "blockwatch_explain_thread":
        return explain_thread(st, int(args["pid"]), int(args["tid"]))
    if name == "blockwatch_wait_graph":
        return wait_graph(st, int(args["pid"]) if "pid" in args else None)
    if name == "blockwatch_send_hierarchy":
        return send_hierarchy(st)
    raise KeyError(name)


def handle(src, msg):
    mid = msg.get("id")
    method = msg.get("method")
    params = msg.get("params") or {}
    if mid is None:  # notification
        return None
    if method == "initialize":
        return {"jsonrpc": "2.0", "id": mid, "result": {
            "protocolVersion": params.get("protocolVersion", DEFAULT_PROTOCOL),
            "capabilities": {"tools": {"listChanged": False}},
            "serverInfo": {"name": SERVER_NAME, "version": SERVER_VERSION},
            "instructions": "Read-only view of a QNX 8.0 system's wait-for graph. Start with "
                            "blockwatch_findings; use blockwatch_explain_thread for any thread "
                            "the user asks about."}}
    if method == "ping":
        return {"jsonrpc": "2.0", "id": mid, "result": {}}
    if method == "tools/list":
        return {"jsonrpc": "2.0", "id": mid, "result": {"tools": TOOLS}}
    if method == "tools/call":
        name = params.get("name")
        if name not in {t["name"] for t in TOOLS}:
            return {"jsonrpc": "2.0", "id": mid,
                    "error": {"code": -32602, "message": "unknown tool: %s" % name}}
        try:
            text = call_tool(src, name, params.get("arguments") or {})
            return {"jsonrpc": "2.0", "id": mid,
                    "result": {"content": [{"type": "text", "text": text}], "isError": False}}
        except Exception as exc:  # report tool failures to the model, not as protocol errors
            return {"jsonrpc": "2.0", "id": mid,
                    "result": {"content": [{"type": "text", "text": "error: %s" % exc}],
                               "isError": True}}
    return {"jsonrpc": "2.0", "id": mid,
            "error": {"code": -32601, "message": "method not found: %s" % method}}


def serve_stdio(src):
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            msg = json.loads(line)
        except ValueError:
            reply = {"jsonrpc": "2.0", "id": None,
                     "error": {"code": -32700, "message": "parse error"}}
        else:
            reply = handle(src, msg)
        if reply is not None:
            sys.stdout.write(json.dumps(reply) + "\n")
            sys.stdout.flush()


def serve_http(src, port):
    class H(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path.startswith("/state.json"):
                try:
                    body = json.dumps(src.state()).encode()
                    code, ctype = 200, "application/json"
                except Exception as exc:
                    body, code, ctype = json.dumps({"error": str(exc)}).encode(), 502, \
                        "application/json"
            elif self.path in ("/", "/index.html", "/viewer.html"):
                with open(os.path.join(HERE, "viewer.html"), "rb") as fp:
                    body = fp.read()
                code, ctype = 200, "text/html; charset=utf-8"
            else:
                body, code, ctype = b"not found", 404, "text/plain"
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *a):
            pass

    httpd = http.server.ThreadingHTTPServer(("127.0.0.1", port), H)
    sys.stderr.write("blockwatch viewer on http://127.0.0.1:%d/\n" % port)
    httpd.serve_forever()


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--ssh", help='command prefix to reach the target, e.g. "ssh -p 2222 root@localhost"')
    ap.add_argument("--json", help="read state from a saved JSON file")
    ap.add_argument("--replay", help="run the host blockwatch on a .bws capture")
    ap.add_argument("--blockwatch", default=os.path.join(HERE, "..", "build", "host", "blockwatch"))
    ap.add_argument("--mount", default="/dev/blockwatch")
    ap.add_argument("--http", type=int, metavar="PORT", help="serve the viewer instead of MCP stdio")
    args = ap.parse_args()
    src = Source(args)
    if args.http:
        serve_http(src, args.http)
    else:
        serve_stdio(src)


if __name__ == "__main__":
    main()
