#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Chime live dashboard (local only).

Reads the QNX target over ssh -- chimed's /dev/chime statistics every 250 ms,
the cast's processes from pidin every second, and (with --blockwatch)
Blockwatch alerts -- and serves a single page at http://127.0.0.1:8765/ that
updates through Server-Sent Events.  Nothing leaves this machine.

  host/dashboard.py [--port 8765] [--blockwatch] [--ssh-config chime/qnx-ssh/config] [--record states.jsonl]
"""
import argparse, json, os, queue, re, subprocess, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
CAST = ['io-snd', 'chimed', 'bodyctl', 'vstate', 'music', 'hog', 'blockwatch']

TARGET_LOOP = r'''
i=0
while :; do
  echo "@@STATS"; cat /dev/chime 2>/dev/null
  i=$((i+1))
  if [ $((i % 4)) -eq 0 ]; then
    echo "@@BOOT"; pidin info 2>/dev/null | sed -n 's/.*BootTime:\(.*\)$/\1/p'
    echo "@@PIDIN"
    pidin -F '%a|%N|%I|%p|%J' 2>/dev/null | grep -E 'io-snd|chimed|bodyctl|vstate|music|hog|blockwatch'
  fi
  echo "@@END"
  sleep 0.25
done
'''

state = {'boot': None, 'reboots': 0, 'restarts': {}, 'lastpid': {}, 'connected': False, 'stats': {}, 'procs': {}, 'events': [], 'intervals': [],
         'nominal': 333, 'window': 25, 't': 0}
lock = threading.RLock()     # event() is called with the lock held
subscribers = []
record = None                # --record: file that gets every published state, one JSON per line


def event(kind, text):
    with lock:
        state['events'].append({'t': time.time(), 'kind': kind, 'text': text})
        del state['events'][:-40]


def parse_stats(text):
    s = {}
    m = re.search(r'periods (\d+)\s+on-time (\d+)\s+near-miss (\d+)\s+underruns (\d+)', text)
    if m: s.update(periods=int(m[1]), on_time=int(m[2]), near_miss=int(m[3]), underruns=int(m[4]))
    m = re.search(r'io-snd reconnects (\d+)', text)
    if m: s['reconnects'] = int(m[1])
    m = re.search(r'ticks (\d+)\s+off-beat (\d+) \(> (\d+) ms from (\d+) ms\)\s+stale-dropped (\d+)', text)
    if m: s.update(ticks=int(m[1]), off_beat=int(m[2]), window=int(m[3]), nominal=int(m[4]), dropped=int(m[5]))
    m = re.search(r'priority (\d+), period', text)
    if m: s['prio'] = int(m[1])
    m = re.search(r'chimes: tick (\d+) tock (\d+) seatbelt (\d+) door (\d+) collision (\d+) boot (\d+)', text)
    if m: s['chimes'] = dict(zip(['tick', 'tock', 'seatbelt', 'door', 'collision', 'boot'], map(int, m.groups())))
    m = re.search(r'intervals (\d+):([ \d]*)', text)
    if m: s['iv_total'], s['iv'] = int(m[1]), [int(x) for x in m[2].split()]
    return s


def parse_pidin(lines):
    procs = {}
    for ln in lines:
        parts = ln.split('|')
        if len(parts) < 5: continue
        pid, name, _tid, prio, st = (p.strip() for p in parts[:5])
        base = os.path.basename(name)
        if base not in CAST: continue
        p = procs.setdefault(base, {'pid': pid, 'threads': []})
        p['threads'].append({'prio': prio, 'state': st})
    return procs


def ssh_cmd(cfg, remote):
    return ['ssh', '-F', cfg, '-o', 'ServerAliveInterval=5', '-o', 'BatchMode=yes', 'qnx', remote]


def reader(cfg):
    last_iv_total = None
    while True:
        try:
            p = subprocess.Popen(ssh_cmd(cfg, TARGET_LOOP), stdout=subprocess.PIPE,
                                 stderr=subprocess.DEVNULL, text=True, bufsize=1)
        except OSError as e:
            event('error', 'ssh failed: %s' % e); time.sleep(3); continue
        with lock: state['connected'] = True
        section, buf = None, []
        for line in p.stdout:
            line = line.rstrip('\n')
            if line in ('@@STATS', '@@PIDIN', '@@BOOT', '@@END'):
                if section == 'STATS' and buf:
                    s = parse_stats('\n'.join(buf))
                    with lock:
                        state['stats'] = s
                        if 'iv_total' in s:
                            tot, iv = s['iv_total'], s['iv']
                            if last_iv_total is None or tot < last_iv_total:
                                new = iv
                            else:
                                new = iv[-(tot - last_iv_total):] if tot > last_iv_total else []
                            last_iv_total = tot
                            state['intervals'].extend(new)
                            del state['intervals'][:-80]
                        state['nominal'] = s.get('nominal', 333); state['window'] = s.get('window', 25)
                elif section == 'BOOT' and buf:
                    with lock:
                        if state.get('boot') and state['boot'] != buf[0].strip():
                            event('down', 'target rebooted')
                            state['reboots'] += 1
                        state['boot'] = buf[0].strip()
                elif section == 'PIDIN':
                    procs = parse_pidin(buf)
                    with lock:
                        prev = state['procs']
                        for name in CAST:
                            if name == 'blockwatch':      # the dashboard runs its own copy too
                                continue
                            a, b = prev.get(name), procs.get(name)
                            last = state['lastpid'].get(name)
                            if b: state['lastpid'][name] = b['pid']
                            if name == 'hog':             # a new storm is not a restart
                                if b and (not a or a['pid'] != b['pid']):
                                    event('up', 'CPU storm started (pid %s)' % b['pid'])
                                elif a and not b:
                                    event('up', 'CPU storm over')
                                continue
                            if b and not a and last and last != b['pid']:   # died and came back between polls
                                state['restarts'][name] = state['restarts'].get(name, 0) + 1
                                event('restart', '%s restarted (pid %s -> %s)' % (name, last, b['pid']))
                            elif a and b and a['pid'] != b['pid']:
                                state['restarts'][name] = state['restarts'].get(name, 0) + 1
                                event('restart', '%s restarted (pid %s -> %s)' % (name, a['pid'], b['pid']))
                            elif a and not b and name == 'hog':
                                event('up', 'CPU storm over')
                            elif a and not b:
                                event('down', '%s stopped or crashed' % name)
                            elif b and not a and prev:
                                event('up', ('CPU storm started (pid %s)' if name == 'hog' else name + ' started (pid %s)') % b['pid'])
                        state['procs'] = procs
                if line == '@@END':
                    publish()
                section, buf = line[2:], []
                continue
            buf.append(line)
        with lock: state['connected'] = False
        publish()
        time.sleep(2)


def blockwatch_reader(cfg):
    # -s 600000: don't report idle server threads as "stuck"; we want inversions and deadlocks
    remote = 'on -p 21 /data/chime/blockwatch --watch -p 170 -s 600000 2>&1'
    while True:
        p = subprocess.Popen(ssh_cmd(cfg, remote), stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                             text=True, bufsize=1)
        for line in p.stdout:
            m = re.search(r'(CRIT|WARN) ([A-Z_]+): (.*)', line)
            if m: event('blockwatch-' + m[1].lower(), 'Blockwatch %s %s: %s' % (m[1], m[2], m[3].strip()))
        time.sleep(3)


def publish():
    with lock:
        state['t'] = time.time()
        msg = json.dumps(state)
        if record:
            record.write(msg + '\n'); record.flush()
    for q in list(subscribers):
        try: q.put_nowait(msg)
        except queue.Full: pass


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *a): pass

    def do_GET(self):
        if self.path in ('/', '/index.html'):
            body = open(os.path.join(HERE, 'dashboard.html'), 'rb').read()
            self.send_response(200); self.send_header('Content-Type', 'text/html; charset=utf-8')
            self.send_header('Content-Length', str(len(body))); self.end_headers(); self.wfile.write(body)
        elif self.path == '/snapshot':           # static page with the current state (for screenshots)
            with lock: snap = json.dumps(state)
            page = open(os.path.join(HERE, 'dashboard.html'), encoding='utf-8').read()
            page = page.replace('<script>\nconst ROLES', '<script>window.__STATE__ = %s;</script>\n<script>\nconst ROLES' % snap, 1)
            body = page.encode()
            self.send_response(200); self.send_header('Content-Type', 'text/html; charset=utf-8')
            self.send_header('Content-Length', str(len(body))); self.end_headers(); self.wfile.write(body)
        elif self.path == '/reset':              # zero the counters, like `echo reset > /dev/chime`
            with lock:
                state['restarts'] = {}; state['events'] = []; state['intervals'] = []
            publish()
            self.send_response(200); self.send_header('Content-Length', '3'); self.end_headers(); self.wfile.write(b'ok\n')
        elif self.path == '/events':
            q = queue.Queue(maxsize=8); subscribers.append(q)
            self.send_response(200); self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache'); self.end_headers()
            try:
                while True:
                    try: msg = q.get(timeout=10)
                    except queue.Empty: msg = None
                    self.wfile.write(b': ping\n\n' if msg is None else ('data: %s\n\n' % msg).encode())
                    self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError):
                pass
            finally:
                subscribers.remove(q)
        else:
            self.send_error(404)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--port', type=int, default=8765)
    ap.add_argument('--blockwatch', action='store_true', help='also stream Blockwatch alerts')
    ap.add_argument('--ssh-config', default=os.path.join(HERE, '..', 'qnx-ssh', 'config'))
    ap.add_argument('--record', metavar='JSONL', help='append every published state to this file (for the video)')
    a = ap.parse_args()
    global record
    if a.record:
        record = open(os.path.expanduser(a.record), 'a')
    threading.Thread(target=reader, args=(a.ssh_config,), daemon=True).start()
    if a.blockwatch:
        threading.Thread(target=blockwatch_reader, args=(a.ssh_config,), daemon=True).start()
    print('Chime dashboard: http://127.0.0.1:%d/' % a.port)
    ThreadingHTTPServer(('127.0.0.1', a.port), Handler).serve_forever()


if __name__ == '__main__':
    main()
