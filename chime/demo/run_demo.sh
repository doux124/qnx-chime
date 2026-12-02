#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Chime demo scenes, run on the QNX target (installed as /data/chime/run_demo.sh).
#
#   run_demo.sh [baseline|storm|inversion|crash|collision|all|stop]
#
# io-snd, chimed and vstate are started and supervised by slm. Each scene starts
# the rest of the cast (music, the turn signal, the CPU storm), lets you listen,
# then prints chimed's own measurements.
D=/data/chime
say()  { printf '\n\033[1m== %s\033[0m\n' "$*"; }
stat() { cat /dev/chime | sed -n "$1"; }
cast() {
  pidin -f an | grep -q 'chime/music' || on -d $D/music >/dev/null 2>&1
  pidin -f an | grep -q 'chime/bodyctl' || on -d $D/bodyctl >/dev/null 2>&1
  sleep 1
}
reset() { echo reset > /dev/chime; }

baseline() {
  say "1. Normal drive: infotainment music, turn signal ticking, then a seatbelt reminder"
  cast; reset; sleep 5; echo seatbelt > /dev/chime; sleep 3
  stat '2p;4p;6p'
}

storm() {
  say "2. CPU storm: 2 threads at priority 20 hammer both cores for 10 s"
  cast; reset
  $D/hog --seconds 10 >/dev/null 2>&1
  stat '2p;4p'
  echo "   (infotainment at priority 10 is starved and stutters: that is by design)"
}

inversion() {
  say "3. A bug: vehicle-state server rebuilt with _NTO_CHF_FIXED_PRIORITY"
  slmctl "stop vstate" >/dev/null 2>&1; sleep 0.5
  on -d $D/vstate --fixed-priority >/dev/null 2>&1; sleep 0.5
  cast; reset
  $D/hog --seconds 10 >/dev/null 2>&1 &
  sleep 1; on -p 21 $D/blockwatch --watch -n 40 -p 170 -s 600000 2>&1 | grep -m 2 -E 'CRIT|WARN'
  wait
  stat '4p'
  say "   Fix: back to the normal channel, so the server inherits the caller's priority"
  slay -f vstate >/dev/null 2>&1; sleep 0.3; slmctl "start vstate" >/dev/null 2>&1; sleep 1
  reset; $D/hog --seconds 8 >/dev/null 2>&1
  stat '4p'
}

crash() {
  say "4. Crash the sound system: kill -9 io-snd 5 times (slm restarts it)"
  cast; reset
  for i in 1 2 3 4 5; do slay -s KILL -f io-snd >/dev/null 2>&1; sleep 3; done
  stat '2p;3p'
  say "   Crash the infotainment player"
  reset; slay -s KILL -f music >/dev/null 2>&1; sleep 4
  stat '2p;4p'
  echo "   reboots: 0"
}

collision() {
  say "5. Collision warning during a CPU storm"
  cast; reset
  $D/hog --seconds 6 >/dev/null 2>&1 &
  sleep 2; echo collision > /dev/chime; wait
  stat '2p;6p'
}

stopall() { slay -f music bodyctl hog >/dev/null 2>&1; }

case "${1:-all}" in
  baseline|storm|inversion|crash|collision) "$1" ;;
  all) baseline; storm; inversion; crash; collision ;;
  stop) stopall ;;
  *) echo "usage: $0 [baseline|storm|inversion|crash|collision|all|stop]"; exit 2 ;;
esac
