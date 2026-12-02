#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Inspect a WAV recorded by QEMU's wav audiodev (stdlib only).

  wavcheck.py rec.wav                       summary: length, level, silent gaps
  wavcheck.py rec.wav --tones 440,523.25    per-0.25 s strongest of the given tones
  wavcheck.py rec.wav --onsets              times where sound starts after silence

QEMU writes the header sizes only on exit, so the data chunk is read to EOF.
"""
import argparse, math, struct, sys


def load(path):
    data = open(path, 'rb').read()
    fmt = data.find(b'fmt ')
    ch = struct.unpack('<H', data[fmt + 10:fmt + 12])[0]
    rate = struct.unpack('<I', data[fmt + 12:fmt + 16])[0]
    d = data.find(b'data') + 8
    n = (len(data) - d) // (2 * ch)
    x = struct.unpack('<%dh' % (n * ch), data[d:d + n * ch * 2])[::ch]
    return rate, x


def goertzel(seg, rate, f):
    w = 2 * math.pi * f / rate
    c = 2 * math.cos(w)
    s1 = s2 = 0.0
    for v in seg:
        s0 = v + c * s1 - s2
        s2, s1 = s1, s0
    return math.sqrt(max(s1 * s1 + s2 * s2 - c * s1 * s2, 0)) / max(len(seg), 1)


def windows(x, rate, ms):
    w = max(1, int(rate * ms / 1000))
    for i in range(0, len(x) - w + 1, w):
        yield i / rate, max(abs(v) for v in x[i:i + w])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('wav')
    ap.add_argument('--tones')
    ap.add_argument('--onsets', action='store_true')
    ap.add_argument('--quiet', type=int, default=600, help='silence threshold (int16 peak)')
    ap.add_argument('--gap-ms', type=float, default=20, help='report silent gaps at least this long')
    ap.add_argument('--win-ms', type=float, default=5, help='analysis window')
    a = ap.parse_args()
    rate, x = load(a.wav)
    print('%s: %.2f s at %d Hz, peak %d' % (a.wav, len(x) / rate, rate, max((abs(v) for v in x), default=0)))
    # silent gaps of >= 20 ms between the first and last sound
    w = list(windows(x, rate, a.win_ms))
    loud = [t for t, p in w if p >= a.quiet]
    if loud:
        first, last = loud[0], loud[-1]
        gaps, start = [], None
        for t, p in w:
            if t < first or t > last:
                continue
            if p < a.quiet and start is None:
                start = t
            elif p >= a.quiet and start is not None:
                if t - start >= a.gap_ms / 1000:
                    gaps.append((start, t - start))
                start = None
        print('sound from %.3f to %.3f s; silent gaps >= %g ms: %d' % (first, last, a.gap_ms, len(gaps)))
        for s, l in gaps[:20]:
            print('  gap at %.3f s, %.0f ms' % (s, l * 1000))
    if a.onsets:
        prev = 0
        for t, p in w:
            if p >= a.quiet and prev < a.quiet:
                print('onset %.3f s' % t)
            prev = p
    if a.tones:
        fs = [float(f) for f in a.tones.split(',')]
        step = int(rate * 0.25)
        for i in range(0, len(x) - step + 1, step):
            seg = x[i:i + step]
            m = {f: goertzel(seg, rate, f) for f in fs}
            best = max(m, key=m.get)
            print('%6.2f s  %-8s %s' % (i / rate, ('%g' % best) if m[best] > 50 else '-',
                                       ' '.join('%g:%.0f' % kv for kv in m.items())))


if __name__ == '__main__':
    sys.exit(main())
