"""flicker.py FILE [MS]: finds flicker in what malum_gpud recorded (touch /tmp/malum-flicker on the Pi, act, remove it, read /tmp/flicker.bin).
A point flickers when it changes and is back at its old colour within MS (default 500). A frame is reported when 2 % of the points do at
the same time, with where on the screen, and what colour they had meanwhile. Moving things (a menu opened and closed) show up too."""
import sys, struct, collections
import numpy as np
d = open(sys.argv[1], 'rb').read(); lim = float(sys.argv[2]) if len(sys.argv) > 2 else 500
n = 16 + 4 * 48 * 27; N = len(d) // n
a = np.frombuffer(d[:N * n], dtype=np.dtype([('t', '<f8'), ('w', '<u4'), ('h', '<u4'), ('p', '<u4', (27, 48))]))
t = a['t']; c = np.stack([(a['p'] >> s & 255).astype(int) for s in (0, 8, 16)], -1)
gaps = np.diff(t)
print(f'{N} frames in {(t[-1] - t[0]) / 1000:.1f} s; while moving (gaps under 200 ms) {np.median(gaps[gaps < 200]):.1f} ms a frame, 95 % under {np.percentile(gaps[gaps < 200], 95):.1f}')
ev = collections.defaultdict(list)
far = lambda x, y: np.abs(x - y).max(-1) > 24
for y in range(27):
    for x in range(48):
        s = c[:, y, x]; ch = np.nonzero(far(s[1:], s[:-1]))[0] + 1
        for i, j in zip(ch, ch[1:]):
            if t[j] - t[i] <= lim and not far(s[i - 1], s[j]) and far(s[i], s[i - 1]): ev[(i, j)].append((x, y, s[i]))
bad = 0
for (i, j), v in sorted(ev.items()):
    if len(v) < 26: continue
    bad += 1; m = np.array([q[2] for q in v]); xs = [q[0] for q in v]; ys = [q[1] for q in v]
    k = 'white' if (m.min(-1) > 235).mean() > .7 else 'black' if (m.max(-1) < 20).mean() > .7 else 'other'
    print(f'{(t[i] - t[0]) / 1000:7.2f} s: {len(v) * 100 / 1296:4.0f} % of the screen {k:5} for {t[j] - t[i]:4.0f} ms ({j - i} frames), x {min(xs) * 100 // 48}-{max(xs) * 100 // 48} %, y {min(ys) * 100 // 27}-{max(ys) * 100 // 27} %')
print('flickers:', bad)
