#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""End-to-end test of host/blockwatch_mcp.py over stdio, using a replayed capture."""
import json
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BW = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "build/host/blockwatch"))
CAPTURE = os.path.join(ROOT, "tests/scenarios/02_send_cycle_deadlock.bws")

fails = 0


def check(cond, what):
    global fails
    if not cond:
        fails += 1
        print("  FAIL:", what)


def main():
    p = subprocess.Popen([sys.executable, "-I", os.path.join(ROOT, "host/blockwatch_mcp.py"),
                          "--replay", CAPTURE, "--blockwatch", BW],
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    nid = [0]

    def rpc(method, params=None, notify=False):
        msg = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            msg["params"] = params
        if not notify:
            nid[0] += 1
            msg["id"] = nid[0]
        p.stdin.write(json.dumps(msg) + "\n")
        p.stdin.flush()
        if notify:
            return None
        return json.loads(p.stdout.readline())

    r = rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                           "clientInfo": {"name": "test", "version": "0"}})
    check(r["result"]["serverInfo"]["name"] == "blockwatch", "initialize")
    rpc("notifications/initialized", notify=True)
    tools = rpc("tools/list")["result"]["tools"]
    check({t["name"] for t in tools} >= {"blockwatch_findings", "blockwatch_explain_thread"},
          "tools/list")

    def call(name, args=None):
        r = rpc("tools/call", {"name": name, "arguments": args or {}})
        return r["result"]["content"][0]["text"], r["result"]["isError"]

    text, err = call("blockwatch_findings")
    check(not err and "DEADLOCK" in text and "send-hierarchy violation" in text, "findings: " + text[:200])
    text, err = call("blockwatch_explain_thread", {"pid": 1001, "tid": 1})
    check(not err and "arm_hmi(1001)/1" in text and "arm_ctl(1002)" in text and "cycle" in text,
          "explain: " + text)
    text, err = call("blockwatch_wait_graph", {"pid": 1003})
    check(not err and "--SEND-->" in text, "wait_graph: " + text)
    text, err = call("blockwatch_send_hierarchy")
    check(not err and "VIOLATION" in text, "send_hierarchy: " + text)
    text, err = call("qnx_pidin", {"pid": 1})
    check(err and "--ssh" in text, "pidin without ssh must be a tool error")
    r = rpc("tools/call", {"name": "nope", "arguments": {}})
    check("error" in r, "unknown tool")
    r = rpc("bogus/method")
    check(r.get("error", {}).get("code") == -32601, "unknown method")
    p.stdin.close()
    p.wait(timeout=10)
    print("mcp checks: %d failure(s)" % fails)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
