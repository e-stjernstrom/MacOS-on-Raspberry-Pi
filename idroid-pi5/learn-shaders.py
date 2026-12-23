#!/usr/bin/env python3
"""learn-shaders.py CAPTURE_DIR CONSTANTS.json MANIFEST [--once]
The graphics plug-in writes each shader CoreAnimation makes into CAPTURE_DIR. This turns them
into MANIFEST lines for malum_gpud (S: a function and its constants, P: a pipeline), adding to
what the file has, while macOS runs. The rules are those of malum-metal's rwa/mk_manifest.py."""
import json, os, re, struct, sys, time
cap, consts, out = sys.argv[1:4]
names = json.load(open(consts))
SZ = {"Bool": "B", "UChar": "B", "Char": "b", "UShort": "H", "Short": "h", "UInt": "I", "Int": "i", "Float": "f", "Half": "H"}
CONST = re.compile(r'"(name|index): ([A-Za-z0-9_]+); type: MTLDataType([A-Za-z0-9]+); value: \(([^)]*)\)"')
S, P, base_of, pending, psos = {}, {}, {}, set(), {}


def encode(t, vals):
    m = re.match(r"([A-Za-z]+?)(\d?)$", t)
    f = SZ[m[1]]
    return b"".join(struct.pack("<" + f, float(v) if f == "f" else int(v)) for v in vals[:int(m[2] or 1)]).hex()


def load():
    if os.path.exists(out):
        for l in open(out):
            t = l.split()
            if len(t) >= 3:
                (S if t[0] == "S" else P).setdefault(t[1], l.strip())


def save():
    with open(out + ".new", "w") as f:
        f.write("\n".join([*S.values(), *P.values()]) + "\n")
    os.replace(out + ".new", out)


def read(p):
    try:
        return open(os.path.join(cap, p), encoding="utf-8", errors="replace").read()
    except OSError:
        return ""


def feed(line):
    p = line.split(" ")
    if len(p) < 4 or p[1] != "WindowServer":
        return
    kv = dict(x.split("=", 1) for x in p[3:] if "=" in x)
    if p[2] == "spec" and p[3] == "L1":
        # the constants come from the text file of the same name: the "c" lines after a "spec" line can
        # be those of an earlier shader, whose object was at the same address
        name = kv.get("name", "-")
        if name != "-" and name not in S:
            base_of[name] = kv["base"]
            pending.add(name)
    elif p[2] == "fn" and p[3] == "L1" and len(p) >= 5 and p[4] not in base_of:
        S.setdefault(p[4], f"S {p[4]} {p[4]}")
    elif p[2] == "pso":
        v, f = kv.get("v", ""), kv.get("f", "")
        if v.startswith("L1:") and f.startswith("L1:") and kv["label"] not in P:
            psos[kv["label"]] = (v[3:], f[3:])


def settle():
    for name in list(pending):
        t = read(f"spec_{name}.txt")
        if not t.strip():
            continue
        nm, a = names.get(base_of[name], {}), []
        for kind, key, ty, v in CONST.findall(t):
            ix = int(key) if kind == "index" else nm.get(key)
            if ix is not None:
                a.append(f"{ix}={encode(ty, [x.strip() for x in v.split(',')])}")
        S[name] = f"S {name} {base_of[name]} {' '.join(a)}"
        pending.discard(name)
    for lab, (v, f) in list(psos.items()):
        t = read("pso_" + re.sub(r"[^A-Za-z0-9_]", "-", lab) + ".txt")
        c = re.search(r"color 0 fmt=(\d+) blend=(\d+) op=(\d+) aop=(\d+) srgb=(\d+) drgb=(\d+) "
                      r"salpha=(\d+) dalpha=(\d+) mask=(\d+)", t)
        if not c or v not in S or f not in S:
            continue
        g = c.groups()
        x = ["a" + ":".join(m) for m in re.findall(r"^attr (\d+) fmt=(\d+) off=(\d+) buf=(\d+)", t, re.M)]
        x += ["l" + ":".join(m) for m in re.findall(r"^layout (\d+) stride=(\d+) step=(\d+) rate=(\d+)", t, re.M)]
        P[lab] = " ".join(["P", lab, v, f, *g[:3], *g[4:], *x])
        del psos[lab]


def main():
    load()
    pos, rest, saved, idx = 0, b"", (len(S), len(P)), os.path.join(cap, "index.txt")
    while True:
        try:
            size = os.path.getsize(idx)
        except OSError:
            size = 0
        if size < pos:
            pos, rest = 0, b""
        if size > pos:
            with open(idx, "rb") as f:
                f.seek(pos)
                b = f.read()
            pos += len(b)
            lines = (rest + b).split(b"\n")
            rest = lines.pop()
            for l in lines:
                try:
                    feed(l.decode("utf-8", "replace"))
                except (KeyError, ValueError) as e:
                    print("skipped:", repr(e), l[:120], flush=True)
        try:
            settle()
        except (KeyError, ValueError, TypeError, struct.error) as e:
            print("skipped:", repr(e), flush=True)
            pending.clear()
        if (len(S), len(P)) != saved:
            save()
            saved = (len(S), len(P))
            print("manifest:", *saved, "waiting:", len(pending), len(psos), flush=True)
        if "--once" in sys.argv:
            return
        time.sleep(0.1)


main()
