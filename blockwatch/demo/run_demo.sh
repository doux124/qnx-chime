#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Start the robotarm demo on the QNX target, with or without an injected bug.
#
#   run_demo.sh clean        healthy pipeline (hmi -> ctl -> act, log)
#   run_demo.sh cycle        arm_act MsgSend()s a fault upward: deadlock in ~0.5 s
#   run_demo.sh latent       upward MsgSend from a helper thread: no hang (yet)
#   run_demo.sh inversion    log channel with _NTO_CHF_FIXED_PRIORITY + CPU hog
#   run_demo.sh abba         two threads, two mutexes, opposite order
#   run_demo.sh stop         slay everything
#
# Run blockwatch alongside it, e.g. in a second ssh session:
#   ./blockwatch -d -p 50 &            then   cat /dev/blockwatch/report
#   ./bwctl watch                (alerts via MsgDeliverEvent pulses)
#   cat /dev/blockwatch/alerts   (blocking read, a deferred reply)
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
BIN=${ROBOTARM:-$HERE/robotarm}
LINKS=/tmp/bwdemo
MODE=${1:-clean}

mkdir -p $LINKS
for r in arm_log arm_act arm_ctl arm_hmi cpu_hog abba; do ln -sf "$BIN" $LINKS/$r; done

stop_demo() { slay -f arm_log arm_act arm_ctl arm_hmi cpu_hog abba >/dev/null 2>&1; }  # not "stop": ksh aliases it

case "$MODE" in
  stop) stop_demo; exit 0 ;;
  clean|cycle|latent|inversion|abba) stop_demo ;;
  *) echo "usage: run_demo.sh clean|cycle|latent|inversion|abba|stop" >&2; exit 1 ;;
esac

LOG_OPTS=""
ACT_OPTS=""
case "$MODE" in
  cycle) ACT_OPTS="--bug=cycle" ;;
  latent) ACT_OPTS="--bug=latent" ;;
  inversion) LOG_OPTS="--fixed-priority --cpu 0" ;;
esac

if [ "$MODE" = abba ]; then
  $LINKS/abba &
  echo "started abba (pid $!)"
  exit 0
fi

$LINKS/arm_log $LOG_OPTS &
$LINKS/arm_act $ACT_OPTS &
$LINKS/arm_ctl &
[ "$MODE" = inversion ] && $LINKS/cpu_hog --prio 25 --cpu 0 --duty 95 &
exec $LINKS/arm_hmi
