#!/usr/bin/env python3
"""patch-guest-bundle.py IN OUT: lets the applications' Metal driver describe pipelines with buffers of unknown contents.

The guest bundle (reims-graphics) gives no reflection for a render pipeline if a buffer in it points to a structure that
the shader names but does not describe (Weather's sky: metal::rasterization_rate_map_data and two more). VFX then
leaves the draw out and asks again without a pause. With this change such a buffer is a structure of size 0 without members, and
all other bindings are described as before. The bundle can only be built on a Mac, so its machine code is changed here:

  if (!n.hasAddressSpace || !n.hasTypeSize || !n.hasTypeAlign) fail     ->  if (!n.hasAddressSpace) fail
  type = Struct; align = 0;                                                 type = Struct; align = 0;
                                                                            if (!size || !alignment) st = nil, go on

Nothing is written if the code is not the one expected. Already changed files are copied."""
import hashlib, struct, sys

LDRB99, LDRB9B, LDRB9C = 0x394266C8, 0x39426EC8, 0x394272C8          # ldrb w8, [x22, #0x99 / #0x9b / #0x9c]
MOV1, STR40, STR3C, NOP = 0x52800028, 0xF90023E8, 0xB9003FFF, 0xD503201F
OLD = [LDRB99, 0x7100051F, None, LDRB9B, None, LDRB9C, None, MOV1, STR40, STR3C]  # None: a branch to the refusal
MOVX10_0 = 0xD280000A

def branch19(w, pc):
    o = (w >> 5) & 0x7FFFF
    return pc + 4 * (o - (1 << 19) if o >> 18 else o)
def branch14(w, pc):
    o = (w >> 5) & 0x3FFF
    return pc + 4 * (o - (1 << 14) if o >> 13 else o)
def tbz0(reg, pc, to): return 0x36000000 | ((((to - pc) // 4) & 0x3FFF) << 5) | reg
def b(pc, to): return 0x14000000 | (((to - pc) // 4) & 0x3FFFFFF)

def patch(s):
    """changes one slice; True if changed, None if it was changed before"""
    w = struct.unpack(f'<{len(s) // 4}I', s[:len(s) // 4 * 4]); hits = []
    for i in range(len(w) - 40):
        if w[i] != LDRB99: continue
        if w[i + 1] & 0xFFF8001F == 0x36000008 and w[i + 2:i + 5] == (MOV1, STR40, STR3C): return None
        if all(o is None or o == w[i + k] for k, o in enumerate(OLD)): hits.append(i)
    if len(hits) != 1: sys.exit(f'not the expected code ({len(hits)} places); nothing written')
    i = hits[0]; at = lambda k: 4 * (i + k)
    refuse = branch19(w[i + 2], at(2))
    if {branch14(w[i + 4], at(4)), branch14(w[i + 6], at(6))} != {refuse}: sys.exit('unexpected branches; nothing written')
    go_on = at(19)                                             # ldrb w8, [x22, #0x98]: the access, with st in x10
    other = refuse - 0x48                                      # sxtb w8, w8: "a binding of %s was not measured"
    if w[i + 19] != 0x394262C8 or w[other // 4] != 0x13001D08: sys.exit('unexpected code after it; nothing written')
    new = [LDRB99, tbz0(8, at(1), other), MOV1, STR40, STR3C, LDRB9B | 1, tbz0(9, at(6), refuse), LDRB9C | 1, tbz0(9, at(8), refuse), NOP]
    for k, v in enumerate(new): struct.pack_into('<I', s, at(k), v)
    for k, v in enumerate((MOVX10_0, b(refuse + 4, go_on), NOP)): struct.pack_into('<I', s, refuse + 4 * k, v)
    return True

def rehash(s):
    """an ad-hoc signature holds a hash of each page: count them again"""
    n, p = struct.unpack_from('<I', s, 16)[0], 32
    for _ in range(n):
        cmd, size = struct.unpack_from('<II', s, p)
        if cmd == 0x1D: sig = struct.unpack_from('<I', s, p + 8)[0]; break
        p += size
    else: return
    for k in range(struct.unpack_from('>I', s, sig + 8)[0]):
        cd = sig + struct.unpack_from('>I', s, sig + 16 + 8 * k)[0]
        if struct.unpack_from('>I', s, cd)[0] != 0xFADE0C02: continue
        ho, _, _, slots, limit = struct.unpack_from('>5I', s, cd + 16); hs, ht, _, pg = s[cd + 36:cd + 40]
        f = {1: hashlib.sha1, 2: hashlib.sha256}.get(ht) or sys.exit('unknown hash; nothing written')
        for j in range(slots):
            a = j << pg; s[cd + ho + j * hs:cd + ho + (j + 1) * hs] = f(s[a:min(a + (1 << pg), limit)]).digest()[:hs]

d = bytearray(open(sys.argv[1], 'rb').read()); done = []
if struct.unpack_from('>I', d)[0] != 0xCAFEBABE: sys.exit('not a universal file; nothing written')
for k in range(struct.unpack_from('>I', d, 4)[0]):
    off, size = struct.unpack_from('>II', d, 8 + 20 * k + 8); s = bytearray(d[off:off + size]); r = patch(s); done.append(r)
    if r: rehash(s); d[off:off + size] = s
open(sys.argv[2], 'wb').write(d); print('changed' if any(done) else 'already changed', len(done), 'slices')
