#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Record the Chime demo scenes for the video (local only).

Runs the scenes on the QNX target through ONE persistent ssh shell (so there is
no per-command ssh handshake between a command and its effect) and logs every
command and output line with a host timestamp, one JSON object per line:

  {"t": 1764300000.123, "k": "cmd"|"out"|"hidden"|"hout"|"mark", "s": "..."}

"cmd"/"out" are what the on-screen terminal shows; "hidden"/"hout" are setup
commands (starting the cast, resetting counters) that are logged but not shown;
"mark" brackets each scene.  The dashboard's --record file and QEMU's WAV use
the same host clock, so the three can be lined up afterwards.

  host/rec_session.py OUT.jsonl [scene ...]     scenes: sfx storm crash inversion bug
  (bug is paced to the video narration in $CHIME_PACE, default ~/qnx-work/chime-video/src/story5.json)
"""
import json, os, re, subprocess, sys, threading, time, urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
CFG = os.path.join(HERE, '..', 'qnx-ssh', 'config')
NOISE = ('post-quantum', 'store now', 'upgraded')


class Shell:
    def __init__(self, path):
        self.log = open(path, 'a')
        self.show = True
        self.done = threading.Event()
        self.p = subprocess.Popen(
            ['ssh', '-F', CFG, '-T', '-o', 'BatchMode=yes', '-o', 'ServerAliveInterval=5', 'qnx',
             'cd /data/chime && PATH=/data/chime:$PATH exec sh 2>&1'],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)
        threading.Thread(target=self._read, daemon=True).start()
        self.run('echo ready', show=False)

    def w(self, kind, s):
        self.log.write(json.dumps({'t': round(time.time(), 4), 'k': kind, 's': s}) + '\n')
        self.log.flush()
        print('%.2f %-6s %s' % (time.time() % 1000, kind, s), flush=True)

    def _read(self):
        for line in self.p.stdout:
            line = line.rstrip('\n')
            if line == '@@DONE':
                self.done.set(); continue
            if any(n in line for n in NOISE):
                continue
            self.w('out' if self.show else 'hout', line)

    def run(self, cmd, show=True, wait=True, timeout=120):
        self.done.clear()
        self.show = show
        self.w('cmd' if show else 'hidden', cmd)
        self.p.stdin.write(cmd + '\necho @@DONE\n'); self.p.stdin.flush()
        if wait and not self.done.wait(timeout):
            self.w('mark', 'TIMEOUT ' + cmd)

    def mark(self, s):
        self.w('mark', s)

    def reset(self):
        """Zero chimed's statistics and the dashboard's counters at the start of a scene."""
        self.run('echo reset > /dev/chime', show=False)
        try:
            urllib.request.urlopen('http://127.0.0.1:8765/reset', timeout=3).read()
            self.w('hidden', 'dashboard reset')
        except OSError as e:
            self.w('mark', 'dashboard reset failed: %s' % e)

    def watch_load(self):
        """Log the CPU used by other host processes every 0.5 s: a take recorded while the host
        was busy has stalls that are not the target's fault, and gets retaken."""
        def loop():
            while True:
                self.log.write(json.dumps({'t': round(time.time(), 3), 'k': 'load', 's': '%.0f' % host_busy()}) + '\n')
                self.log.flush()
                time.sleep(0.5)
        threading.Thread(target=loop, daemon=True).start()


def host_busy():
    out = subprocess.run(['ps', '-Ao', 'pcpu=,comm='], capture_output=True, text=True).stdout
    return sum(float(l.split(None, 1)[0]) for l in out.splitlines()
               if l.strip() and 'qemu-system' not in l and 'ssh' not in l.split(None, 1)[1])


CAST = ("pidin -f an | grep -q 'chime/music' || on -d music >/dev/null 2>&1; "
        "pidin -f an | grep -q 'chime/bodyctl' || on -d bodyctl >/dev/null 2>&1; sleep 1")
QUIET = 'slay -f music bodyctl hog >/dev/null 2>&1; sleep 1'


def sfx(sh):
    """Each safety sound on its own, with nothing else playing, to replace the video's placeholders."""
    sh.mark('sfx begin')
    sh.run(QUIET, show=False)
    for v in ('seatbelt', 'collision', 'door', 'boot'):
        sh.run('echo %s > /dev/chime' % v, show=False)
        time.sleep(3.5)
    sh.run('on -d bodyctl >/dev/null 2>&1', show=False)      # the turn signal alone
    time.sleep(6)
    sh.run(QUIET, show=False)
    sh.mark('sfx end')


def storm(sh):
    """Line 7: both cores flooded at priority 20; music (10) starves, ticks (chimed 60) keep time."""
    sh.mark('storm begin')
    sh.run(CAST, show=False)
    sh.reset()
    time.sleep(4)                                             # a few seconds of normal drive first
    sh.mark('storm hog')
    sh.run('hog --threads 2 --prio 20 --seconds 12')
    time.sleep(3)
    sh.mark('storm end')


def crash(sh):
    """Line 8: kill -9 the sound system five times; slm restarts it each time."""
    sh.mark('crash begin')
    sh.run(CAST, show=False)
    sh.reset()
    time.sleep(3)
    sh.mark('crash kills')
    sh.run('for i in 1 2 3 4 5; do slay -s KILL -f io-snd; sleep 1.5; done')
    time.sleep(5)
    sh.mark('crash end')


def inversion(sh):
    """Lines 9-10, one continuous take paced to the narration: vstate rebuilt with
    _NTO_CHF_FIXED_PRIORITY ("...rebuilt with a fixed-priority channel"), then the CPU storm
    ("...and suddenly the ticks drift"), then Blockwatch at the start of line 10, which names
    the chain.  Then the fix (hidden), so the target ends in a clean state."""
    sh.mark('inversion begin')
    sh.run(CAST, show=False)
    sh.reset()
    time.sleep(4)
    t0 = time.time()
    sh.mark('inversion bug')                                  # = narration line 9, word 0
    at = lambda s: time.sleep(max(0.0, t0 + s - time.time()))
    at(1.3)
    sh.run('slmctl "stop vstate"; on -d vstate --fixed-priority')
    at(5.0)
    sh.run('on -d hog --threads 2 --prio 20 --seconds 30 >/dev/null')
    at(10.5)                                                  # = line 10 starts
    sh.mark('inversion blockwatch')
    sh.run('on -p 21 blockwatch --once -n 14 -p 170 -s 600000', timeout=60)
    time.sleep(2)
    sh.mark('inversion fix')
    sh.run('slay -f hog vstate >/dev/null 2>&1; sleep 0.3; slmctl "start vstate"', show=False)
    time.sleep(3)
    sh.mark('inversion end')


PACE = os.path.expanduser(os.environ.get('CHIME_PACE', '~/qnx-work/chime-video/src/story5.json'))
LN = dict(bug=10, blockwatch=12, fix=13)     # line numbers in the narration (video src/story/ids.ts)
LEAD_S, GAP_S = 0.8, 0.45                    # the video's timeline (src/timeline.ts)


def pace():
    """Line starts and word times of the video's narration, so a take can land each command on
    the word that describes it."""
    lines, t = {}, LEAD_S
    for l in json.load(open(PACE)):
        lines[l['id']] = dict(l, start=t); t += l['duration'] + GAP_S
    def word(lid, prefix):
        key = lambda w: re.sub(r'[^a-z0-9]', '', w.lower())
        for w in lines[lid]['words']:
            if key(w['w']).startswith(key(prefix)):
                return lines[lid]['start'] + w['start']
        raise KeyError('%r not in line %d' % (prefix, lid))
    return lines, word


def bug(sh):
    """Story lines 8-11 as ONE take paced to the narration: the CPU storm, then vstate rebuilt
    with _NTO_CHF_FIXED_PRIORITY (ticks drift), [line 9: the explainer diagram; the take runs on],
    Blockwatch (line 10), then the fix under the same storm (line 11)."""
    lines, word = pace()
    base = lines[LN['bug']]['start']
    sh.mark('bug pre')
    sh.run(CAST, show=False)
    sh.reset()
    time.sleep(4)
    t0 = time.time()
    sh.mark('bug begin')                                       # = line 8, word 0
    at = lambda v: time.sleep(max(0.0, t0 + (v - base) - time.time()))
    at(word(LN['bug'], 'storm'))
    sh.run('on -d hog --threads 2 --prio 20 --seconds 80 >/dev/null')
    at(word(LN['bug'], 'fixed'))
    sh.run('slmctl "stop vstate"; on -d vstate --fixed-priority')
    at(word(LN['blockwatch'], 'detector'))        # "...a second tool: an inversion detector." (story5)
    sh.run('on -p 21 blockwatch --once -n 14 -p 170 -s 600000', timeout=60)
    at(word(LN['fix'], 'flag'))
    sh.run('slay vstate; on -d vstate')
    at(lines[LN['fix']]['start'] + lines[LN['fix']]['duration'] + GAP_S + 2.0)
    sh.mark('bug end')
    sh.run('slay -f hog vstate >/dev/null 2>&1; sleep 0.3; slmctl "start vstate"', show=False)
    time.sleep(2)


SCENES = {'sfx': sfx, 'storm': storm, 'crash': crash, 'inversion': inversion, 'bug': bug}


def chimed_counts():
    """(periods, ticks) from the dashboard's latest state."""
    st = json.loads(urllib.request.urlopen('http://127.0.0.1:8765/snapshot', timeout=5).read().decode()
                    .split('window.__STATE__ = ', 1)[1].split(';</script>', 1)[0])
    s = st.get('stats', {})
    return s.get('periods', 0), s.get('ticks', 0)


def wait_healthy(sh, max_wait=600):
    """Wait until the audio pipeline is flowing: chimed's 5 ms periods advance at close to
    200 per second.  (Under heavy host load QEMU is starved and the guest's audio stalls; a take
    must never start on a stalled system.)"""
    t0 = time.time()
    while time.time() - t0 < max_wait:
        p0, _ = chimed_counts(); time.sleep(2); p1, _ = chimed_counts()
        rate = (p1 - p0) / 2.0
        if rate > 170:
            sh.w('hidden', 'healthy: %.0f periods/s' % rate)
            return True
        print('waiting for the audio pipeline (%.0f periods/s)' % rate, flush=True)
        time.sleep(3)
    sh.mark('audio pipeline never became healthy')
    return False


def wait_quiet(sh, limit=250.0, max_wait=900):
    """Wait until other host processes (not QEMU, not us) use < limit % CPU, so host load
    does not stall the emulated target mid-scene."""
    t0 = time.time()
    while time.time() - t0 < max_wait:
        busy = host_busy()
        if busy < limit:
            return
        print('waiting for the host to go quiet (%.0f%% CPU in other processes)' % busy, flush=True)
        time.sleep(5)
    sh.mark('host never went quiet')

if __name__ == '__main__':
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    names = sys.argv[2:] or ['storm', 'crash', 'bug']
    sh = Shell(os.path.expanduser(sys.argv[1]))
    sh.watch_load()
    for n in names:
        wait_quiet(sh)
        sh.run(CAST, show=False)          # the cast must be running for the health check
        if not wait_healthy(sh, max_wait=120):
            sh.mark('SKIPPED %s: audio pipeline stalled' % n)
            continue
        SCENES[n](sh)
        time.sleep(2)
    sh.run('slay -f music bodyctl hog >/dev/null 2>&1; true', show=False)
    sh.p.stdin.close()
