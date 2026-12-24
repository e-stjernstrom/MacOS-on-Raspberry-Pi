#!/usr/bin/env python3
"""Joins macOS's Wi-Fi menu to the Pi's own Wi-Fi.

ikernel plays a Wi-Fi card for macOS. What macOS asks of that card (look for networks, join one, on, off) comes here through
ikernel's --wifi-socket, and NetworkManager does it. What the radio reports goes back the same way.

  wifi-link.py SOCKET          with NetworkManager (as root)
  wifi-link.py --fake SOCKET   made-up networks, for a test without a radio (the password of "idroid lab" is "password123")

Passwords are never printed, and never part of a command line; NetworkManager keeps them in files only root can read.
"""
import fcntl, hashlib, json, os, re, socket, struct, subprocess, sys, threading, time, uuid

OPEN, WEP, WPA2, WPA3, EAP, WPA23 = 1, 2, 3, 4, 5, 6
KNOWN = "/etc/NetworkManager/system-connections/"


def say(*a): print(*a, flush=True)


def run(*a, wait=20):
    try: p = subprocess.run(a, capture_output=True, text=True, timeout=wait)
    except (OSError, subprocess.TimeoutExpired) as e: return 1, str(e)
    return p.returncode, p.stdout if p.returncode == 0 else p.stderr


def quoted(t):
    """a value for NetworkManager's files; other control characters could start a line of their own"""
    return "".join({"\\": "\\\\", " ": "\\s", "\t": "\\t"}.get(c, c if c.isprintable() else "?") for c in t)


def fields(line): return [x.replace("\\:", ":").replace("\\\\", "\\") for x in re.split(r"(?<!\\):", line)]


class NetworkManager:
    def __init__(self):
        self.dev, self.scanned = None, 0
        self.find()

    def find(self):
        for l in run("nmcli", "-t", "-f", "DEVICE,TYPE", "device")[1].splitlines():
            if fields(l)[1:] == ["wifi"]: self.dev = fields(l)[0]; break

    def networks(self, look):
        if not self.dev: self.find()  # early in the boot there may be none yet
        look = look and time.time() - self.scanned > 8  # NetworkManager refuses to look again at once
        rc, t = run("nmcli", "-t", "-f", "IN-USE,SSID-HEX,BSSID,FREQ,SIGNAL,SECURITY,RSN-FLAGS", "device", "wifi", "list",
                    "ifname", self.dev or "", "--rescan", "yes" if look else "no")
        if look: self.scanned = time.time()
        if rc: say("no list of networks:", t.strip()[:200])
        out = []
        for l in t.splitlines() if not rc else ():
            use, ssid, bssid, freq, sig, sec, rsn = (fields(l) + [""] * 7)[:7]
            sae, psk = "WPA3" in sec or "sae" in rsn, "psk" in rsn or "WPA2" in sec or "WPA1" in sec
            kind = EAP if "802.1X" in sec else WPA23 if sae and psk else WPA3 if sae else WPA2 if psk else WEP if "WEP" in sec else OPEN
            try: out.append((use == "*", bytes.fromhex(ssid), bytes.fromhex(bssid.replace(":", "")), int(freq.split()[0]), int(sig) // 2 - 100, kind))
            except ValueError: pass
        return out

    def level(self):
        """dBm of the connection, from the kernel"""
        try:
            for l in open("/proc/net/wireless"):
                if l.strip().startswith((self.dev or "?") + ":"): return int(float(l.split()[3]))
        except (OSError, ValueError, IndexError): pass

    def rate(self):
        """Mbit/s of the connection (SIOCGIWRATE)"""
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
                return max(struct.unpack("16xi12x", fcntl.ioctl(s, 0x8B21, struct.pack("16s16x", (self.dev or "").encode())))[0] // 1000000, 0)
        except OSError: return 0

    def powered(self): return run("nmcli", "radio", "wifi")[1].strip() == "enabled"

    def power(self, on):
        rc, t = run("nmcli", "radio", "wifi", "on" if on else "off")
        if rc: say("switching failed:", t.strip()[:200])

    def active(self):
        for l in run("nmcli", "-t", "-f", "NAME,UUID,DEVICE", "connection", "show", "--active")[1].splitlines():
            if fields(l)[2:] == [self.dev]: return fields(l)[1]

    def saved(self, ssid):
        """NetworkManager's own entries for a network, the one used last first"""
        got = []
        for l in run("nmcli", "-t", "-f", "UUID,TYPE,TIMESTAMP", "connection", "show")[1].splitlines():
            u, t, when = fields(l)[:3]
            if t == "802-11-wireless" and run("nmcli", "-g", "802-11-wireless.ssid", "connection", "show", u)[1].rstrip("\n") == ssid.decode("utf-8", "replace"):
                got.append((int(when or 0), u))
        return [u for _, u in sorted(got, reverse=True)]

    def join(self, ssid, key, form, kind):
        """0 or an error: 1 failed, 2 not found, 5 wrong password (numbers of this program)"""
        before = self.active()
        if not form:
            for u in self.saved(ssid):
                if not run("nmcli", "--wait", "30", "connection", "up", "uuid", u, wait=40)[0]: return 0
        name, u = "macos-" + ssid.hex(), str(uuid.uuid4())
        text = (f"[connection]\nid={quoted(ssid.decode('utf-8', 'replace'))}\nuuid={u}\ntype=wifi\ninterface-name={self.dev}\n"
                f"[wifi]\nmode=infrastructure\nssid={';'.join(str(b) for b in ssid)};\n")
        if form:
            psk = key.hex() if form == 1 else quoted(key.decode("utf-8", "replace"))
            text += f"[wifi-security]\nkey-mgmt={'sae' if kind == WPA3 and form == 2 else 'wpa-psk'}\npsk={psk}\n"
        text += "[ipv4]\nmethod=auto\n[ipv6]\nmethod=auto\n"
        path, old = KNOWN + name + ".nmconnection", None
        try: old = open(path, "rb").read()
        except OSError: pass
        self.write(path, text.encode())
        rc, t = run("nmcli", "--wait", "30", "connection", "up", "uuid", u, wait=40)
        if not rc: return 0
        say("join failed:", t.strip()[:200])
        if old: self.write(path, old)  # as it was
        else: run("nmcli", "connection", "delete", "uuid", u)
        if before: run("nmcli", "--wait", "20", "connection", "up", "uuid", before, wait=30)
        return 5 if "ecrets" in t else 2 if "not be found" in t else 1

    def write(self, path, data):
        fd = os.open(path + ".new", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "wb") as f: f.write(data)
        os.replace(path + ".new", path)
        run("nmcli", "connection", "load", path)

    def changes(self, wake):
        while True:
            try:
                p = subprocess.Popen(["nmcli", "monitor"], stdout=subprocess.PIPE)
                for _ in p.stdout: wake.set()
            except OSError: pass
            time.sleep(5)


class Fake:
    LIST = [(b"idroid lab", b"\2\0\0\0\0\1", 5180, -48, WPA2), (b"idroid lab", b"\2\0\0\0\0\2", 2437, -55, WPA2),
            ("Café Größe".encode(), b"\2\0\0\0\0\3", 5745, -67, WPA23), (b"open guest", b"\2\0\0\0\0\4", 2412, -71, OPEN),
            (b"office", b"\2\0\0\0\0\5", 5500, -74, EAP), (b"only WPA3", b"\2\0\0\0\0\6", 5220, -60, WPA3)]

    def __init__(self): self.at, self.on = b"open guest", True
    def networks(self, look):
        if look: time.sleep(1.5)
        return [(s == self.at, s, b, f, r, k) for s, b, f, r, k in self.LIST] if self.on else []
    def level(self): return next((r for s, _, _, r, _ in self.LIST if s == self.at), None)
    def rate(self): return 433
    def powered(self): return self.on
    def power(self, on): self.on = on
    def changes(self, wake): self.wake = wake
    def join(self, ssid, key, form, kind):
        time.sleep(1)
        if ssid not in [x[0] for x in self.LIST]: return 2
        pmk = hashlib.pbkdf2_hmac("sha1", b"password123", ssid, 4096, 32)
        if kind not in (0, OPEN) and key not in (pmk, b"password123"): return 5
        self.at = ssid
        if os.environ.get("FAKE_MOVE"):  # the test's computer gets another address with each network, a moment later
            threading.Timer(1.5, self.move).start()
        return 0
    def move(self):
        j = lambda *a: json.loads(subprocess.run(["ip", "-j", "-4", *a], capture_output=True, text=True).stdout)
        r = j("route", "show", "default")[0]; a = j("addr", "show", "dev", r["dev"])[0]["addr_info"][0]
        n = a["local"].split("."); n[2] = str((int(n[2]) + 7) % 200)
        for c in (["addr", "flush", "dev", r["dev"]], ["addr", "add", ".".join(n) + f"/{a['prefixlen']}", "dev", r["dev"]], ["route", "add", "default", "via", r["gateway"]]):
            subprocess.run(["ip", *c])
        say("the computer's address is another one now"); self.wake.set()


class Link:
    def __init__(self, path, radio):
        self.path, self.radio, self.wake, self.s, self.lock, self.looking = path, radio, threading.Event(), None, threading.Lock(), False
        self.last = None
        threading.Thread(target=radio.changes, args=(self.wake,), daemon=True).start()

    def send(self, b):
        with self.lock: self.s.sendall(b)

    def tell(self, nets=None):
        """the state of the card"""
        on = self.radio.powered(); nets = self.radio.networks(False) if nets is None else nets
        now = next((n for n in nets if n[0]), None) if on else None
        _, ssid, bssid, freq, sig, kind = now or (0, b"", bytes(6), 0, 0, 0)
        level = (self.radio.level() if now else None) or sig
        self.last = level
        self.send(b"IDWF" + struct.pack("<IIiII12xI32s6sB9x", on, bool(now), level, freq, self.radio.rate() if now else 0, len(ssid), ssid, bssid, kind))

    def list(self, look):
        nets = self.radio.networks(look)[:64]
        self.send(b"IDWN" + struct.pack("<II", len(nets), look) + b"".join(struct.pack("<32sB6sBiI", s, len(s), b, k, r, f) for _, s, b, f, r, k in nets))
        return nets

    def look(self):
        try: self.tell(self.list(True))
        except OSError: pass
        finally: self.looking = False

    def join(self, number, ssid, key, form):
        nets = self.radio.networks(False)
        err = 0
        if not any(n[0] and n[1] == ssid for n in nets):  # else: we are on it already, and a new start would only cut the line
            kind = max((n[5] for n in nets if n[1] == ssid), default=0)
            err = self.radio.join(ssid, key, form, kind)
        say("join", number, "ended:", err)
        try:
            if not err: self.tell()
            self.send(b"IDWA" + struct.pack("<Ii", number, err)); self.wake.set()
        except OSError: pass

    def requests(self, s):
        b = b""
        while True:
            d = s.recv(4096)
            if not d: return
            b += d
            while len(b) >= 116:
                kind, value, sl, kl, form, _, ssid, key = struct.unpack("<4xIIBBBB32s64s4x", b[:116]); b = b[116:]
                ssid, key = ssid[:sl], key[:kl]
                say("asked:", {1: "scan", 2: "join", 3: "power"}.get(kind, kind), value if kind != 1 else "", f"key form {form}, {kl} bytes" if kind == 2 else "")
                if kind == 1 and not self.looking:
                    self.looking = True; threading.Thread(target=self.look, daemon=True).start()
                elif kind == 2: threading.Thread(target=self.join, args=(value, ssid, key, form), daemon=True).start()
                elif kind == 3 and not value and time.time() - self.since < 90 and not isinstance(self.radio, Fake):
                    say("not switched off: macOS has only just started, and the Pi's own state counts"); self.wake.set()
                elif kind == 3: self.radio.power(bool(value)); self.wake.set()

    def serve(self):
        while True:
            s = socket.socket(socket.AF_UNIX)
            try: s.connect(self.path)
            except OSError: s.close(); time.sleep(.3); continue
            self.s, self.since = s, time.time(); say("joined to ikernel")
            try:
                self.tell(); self.list(False)
                t = threading.Thread(target=self.reader, args=(s,), daemon=True); t.start()
                while t.is_alive():
                    if self.wake.wait(5):
                        time.sleep(.3); self.wake.clear(); self.tell()  # several changes come at once
                    elif (l := self.radio.level()) is not None and self.last is not None and abs(l - self.last) >= 4: self.tell()
            except OSError: pass
            s.close(); say("ikernel is gone")

    def reader(self, s):
        try: self.requests(s)
        except OSError: pass
        finally: self.wake.set()


if __name__ == "__main__":
    a = sys.argv[1:]
    if not a or a[0] in ("-h", "--help"): raise SystemExit(__doc__)
    Link(a[-1], Fake() if a[0] == "--fake" else NetworkManager()).serve()
