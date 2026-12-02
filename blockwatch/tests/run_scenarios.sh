#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Replays every scenario through the CLI and checks:
#   - the exit status matches the scenario's "#expect-exit N" line,
#   - --format json produces valid JSON,
#   - --format dot and senddot produce a digraph.
set -u
BW=${1:?usage: run_scenarios.sh path/to/blockwatch scenario_dir}
DIR=${2:?}
fail=0
n=0
for f in "$DIR"/*.bws; do
  n=$((n + 1))
  want=$(sed -n 's/^#expect-exit \([0-9]*\).*/\1/p' "$f")
  "$BW" --replay "$f" >/dev/null 2>&1
  got=$?
  if [ -n "$want" ] && [ "$got" != "$want" ]; then
    echo "  FAIL $f: exit $got, expected $want"; fail=$((fail + 1))
  fi
  if ! "$BW" --replay "$f" --format json 2>/dev/null | python3 -I -m json.tool >/dev/null; then
    echo "  FAIL $f: invalid JSON"; fail=$((fail + 1))
  fi
  for fmt in dot senddot; do
    if ! "$BW" --replay "$f" --format $fmt 2>/dev/null | head -1 | grep -q '^digraph'; then
      echo "  FAIL $f: bad $fmt output"; fail=$((fail + 1))
    fi
  done
done
echo "cli scenario checks: $n file(s), $fail failure(s)"
[ "$fail" -eq 0 ]
