#!/usr/bin/env python3
"""vclient.py SOCKET STREAM.hevc W H DEPTH [REF.yuv] [--aerial PW PH] [--save N FILE]: stands in for ikernel. Sends the pictures one by
one (decode order), checks tags, compares each picture with the reference (display order, tight NV12/P010) by content."""
import hashlib, socket, struct, sys, time
a = sys.argv[1:]
def opt(n, k):
    if n in a:
        i = a.index(n); v = a[i+1:i+1+k]; del a[i:i+1+k]; return v
aer = opt("--aerial", 2); save = opt("--save", 2)
path, stream, w, h, depth = a[0], a[1], int(a[2]), int(a[3]), int(a[4]); ref = a[5] if len(a) > 5 else None
d = open(stream, "rb").read()
nals = []; i = d.find(b"\0\0\1")
while i >= 0:
    j = d.find(b"\0\0\1", i+3); e = j if j >= 0 else len(d)
    n = d[i+3:e]
    if j >= 0 : n = n.rstrip(b"\0")
    nals.append(n); i = j
head = {}; aus = []; cur = []
for n in nals:
    t = n[0] >> 1 & 63
    if t in (32, 33, 34): head.setdefault(t, n); continue
    if t >= 35: continue
    if n[2] & 0x80 and cur: aus.append(cur); cur = []   # first_slice_segment_in_pic_flag
    cur.append(n)
if cur: aus.append(cur)
s = socket.socket(socket.AF_UNIX); s.connect(path)
def rd(n):
    b = b""
    while len(b) < n:
        c = s.recv(min(n-len(b), 1<<20))
        if not c: raise SystemExit("closed by the other side after %d of %d" % (len(b), n))
        b += c
    return b
print("greeting %#x" % rd(1)[0])
if aer:
    s.sendall(b"IHA0"); print("wallpaper", rd(1)); s.sendall(struct.pack(">5I", 0x49485632, w, h, *map(int, aer)))
else: s.sendall(struct.pack(">3I", 0x49485631, w, h))
for t in (32, 33, 34): s.sendall(struct.pack(">I", len(head[t])) + head[t])
st = struct.unpack(">I", rd(4))[0]; ow, oh = w, h
if aer: lay, ow, oh = struct.unpack(">3I", rd(12))
bpp = 2 if st == 10 else 1; size = ow*oh*3//2*bpp
print("status", st, "size", ow, oh, "pictures", len(aus))
got = []; t0 = time.time(); worst = 0
for k, u in enumerate(aus, 1):
    b = b"".join(b"\0\0\0\1"+n for n in u); t = time.time()
    s.sendall(struct.pack(">II", len(b), k) + b)
    while (tag := struct.unpack(">I", rd(4))[0]):
        p = rd(size)
        if tag != k: print("tag", tag, "for", k)
        got.append(hashlib.md5(p).hexdigest())
        if save and k == int(save[0]): open(save[1], "wb").write(p)
    if k > 1: worst = max(worst, time.time()-t)
s.sendall(struct.pack(">I", 0)); rd(4)
el = time.time()-t0
print("%d pictures, %.1f a second, slowest %.0f ms" % (len(got), len(got)/el, worst*1000))
if ref:
    want = open(ref).read().split()
    print("reference", len(want), "same set:", sorted(got) == sorted(want), "missing", len(set(want)-set(got)), "wrong", len(set(got)-set(want)))
