#!/usr/bin/env python3
"""webkit-plain.py ROOT NOTE [on|off]: WebKit writes FRINT32Z into the code it makes from JavaScript without asking whether the
processor has it (Armv8.5; an M1 has, a Pi 5 has not). ikernel does it in software, but each is a trap of 1.3 us, and it stands
in every `x | 0`, Math.floor and array index made from a double: loops became 200 times slower.
Changed in the places of JavaScriptCore that write it, results the same:
  double to int32   the integer is there already (FCVTNS): SCVTF turns it back and the comparison that follows says the same
  % and FTL's try   FRECPE never equals its operand, so the comparison sends it to the general way
NOTE keeps the words as they were; `off` puts them back."""
import json, os, re, struct, sys
root, note = sys.argv[1:3]; want = (sys.argv[3:] or ["on"])[0] == "on" and " frint" not in open("/proc/cpuinfo").read()
cache = root + "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e"

def put(words, new):
    n = 0
    for f, off, a, b in words:  # all are looked at before any is written
        with open(cache + f, "rb") as h: h.seek(off); now = struct.unpack("<I", h.read(4))[0]
        if now not in (a, b): raise SystemExit(f"webkit: {f} {off:#x} is {now:#x}, nothing changed")
    for f, off, a, b in words:
        fd = os.open(cache + f, os.O_RDWR); to = b if new else a
        if struct.unpack("<I", os.pread(fd, 4, off))[0] != to: os.pwrite(fd, struct.pack("<I", to), off); os.fsync(fd); n += 1
        os.close(fd)
    return n

if os.path.exists(note):
    n = put(json.load(open(note)), want)
    if n: print("webkit:", n, "words", "changed" if want else "as they were")
    raise SystemExit
if not want: raise SystemExit
main = open(cache, "rb").read(); maps = []
for f in [""] + sorted(n[len("dyld_shared_cache_arm64e"):] for n in os.listdir(os.path.dirname(cache)) if re.fullmatch(r"dyld_shared_cache_arm64e\.\d+", n)):
    with open(cache + f, "rb") as h: b = h.read(4096)
    o, k = struct.unpack_from("<II", b, 16)
    for i in range(k):
        a, s, fo, _, prot = struct.unpack_from("<QQQII", b, o + 32 * i)
        if prot & 4: maps.append((a, s, fo, f))
io, ic = struct.unpack_from("<II", main, 0x1C0); base = None
for i in range(ic):
    a, _, _, po, _ = struct.unpack_from("<QQQII", main, io + 32 * i)
    if main[po:main.index(b"\0", po)].decode().endswith("JavaScriptCore.framework/Versions/A/JavaScriptCore"): base = a; break
if not base: raise SystemExit("webkit: JavaScriptCore was not found")
a, s, fo, f = next(m for m in maps if m[0] <= base < m[0] + m[1])
with open(cache + f, "rb") as h:
    h.seek(fo + base - a); head = h.read(4096); size = struct.unpack_from("<Q", head, 32 + 32)[0]
    h.seek(fo + base - a); text = h.read(size)
at0 = fo + base - a; words = []; one = 0; many = 0
w = lambda p: struct.unpack_from("<I", text, p)[0]
for m in re.finditer(rb"(?s)[\x00-\x1f][\x00-\xff]\xa3\x72", text):  # movk wN, #0x1e68, lsl #16
    p = m.start()
    if p % 4 or w(p) & 0xFFFFFFE0 != 0x72A3CD00: continue
    r = w(p) & 31
    if w(p - 4) == 0x52880000 | 0x1F << 5 | r:  # mov wN, #0x401f: branchConvertDoubleToInt32, FRINT32Z d31, src
        # add x0, x19, #0x38; orr w1, wSRC5, wN. The integer's register came in as the third argument, kept in x21
        o = w(p + 8)
        if o & 0xFFE0FC1F != 0x2A000001 | r << 16 and o & 0xFFFFFFFF != 0x2A080301: raise SystemExit("webkit: not as expected")
        if not any(w(p - 4 * k) == 0xAA0203F5 for k in range(1, 48)): raise SystemExit("webkit: x21 is not the integer's register")
        words += [(f, at0 + p - 4, w(p - 4), 0x52800000 | 0x1F << 5 | r), (f, at0 + p, w(p), 0x72A00000 | 0x1E62 << 5 | r), (f, at0 + p + 8, o, 0x2A151400 | r << 5 | 1)]; one += 1
    elif w(p - 4) == 0x52880000 | r:  # mov wN, #0x4000
        if any(w(p + 4 * k) & 0xFFFFFFE0 == 0x5140A000 | r << 5 for k in range(1, 40)): continue  # only the base for FRINTZ's word
        words += [(f, at0 + p - 4, w(p - 4), 0x52800000 | 0xD800 << 5 | r), (f, at0 + p, w(p), 0x72A00000 | 0x5EE1 << 5 | r)]; many += 1
if one != 1 or many != 3: raise SystemExit(f"webkit: {one} and {many} places found, expected 1 and 3: nothing changed")
with open(note + ".new", "w") as h: json.dump(words, h); h.flush(); os.fsync(h.fileno())
os.replace(note + ".new", note)
print("webkit:", put(words, True), "words changed: FRINT32Z is no longer written")
