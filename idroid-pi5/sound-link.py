#!/usr/bin/env python3
"""Shows the Pi's sound devices to macOS and plays and records on them, for the driver audio-src/pi_audio.c.

Every sound card, screen with sound and connected Bluetooth speaker is a device of its own in macOS, under its real name.
macOS chooses among them and keeps the volume of each. The driver connects to a socket inside macOS's folder; what is said
there is at the top of pi_audio.c.

SOUND in /boot/firmware/idroid.txt:  auto = all,  usb, bluetooth, hdmi = only that kind,  off = none
  sound-link.py --list     what there is
  sound-link.py --fake     two made-up devices that write what they get to /tmp/sound-NAME.raw, for a test without a sound card
"""
import array, ctypes, fcntl, glob, os, re, socket, struct, subprocess, sys, termios, threading, time

SOCKET = os.environ.get("SOUND_SOCKET", "/opt/idroid/root/private/var/idroid/sound.sock")
WANT = os.environ.get("SOUND", "auto").strip().lower() or "auto"
FAKE = "--fake" in sys.argv
HELLO, LIST, RATE, READY = 0x43534449, 0x4C534449, 0x52534449, 0x4B4F4449
CUSHION, BUFFER = 0.050, 0.120  # seconds of sound kept ahead, and room for it
USB, HDMI, BLUE = (int.from_bytes(x, "big") for x in (b"usb ", b"hdmi", b"blue"))
A = None if FAKE else ctypes.CDLL("libasound.so.2")
if A:
    A.snd_pcm_writei.restype = A.snd_pcm_readi.restype = ctypes.c_long
    A.snd_pcm_writei.argtypes = A.snd_pcm_readi.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_ulong]
    A.snd_strerror.restype = ctypes.c_char_p


def say(*a): print("sound:", *a, flush=True)


def text(path):
    try: return open(path, errors="replace").read().strip()
    except OSError: return ""


# ---- what there is: (name of its own, name, maker, kind, plays?, frames a second, ALSA's name) ----

def usb():
    for c in sorted(glob.glob("/proc/asound/card[0-9]*")):
        ident, stream = text(c + "/usbid"), text(c + "/stream0")
        if not ident: continue
        n = c.rsplit("card", 1)[1]
        name = re.search(rf"^\s*{n} \[.*?\]: \S+ - (.+)$", text("/proc/asound/cards"), re.M)
        dev = os.path.realpath(f"/sys/class/sound/card{n}/device/..")
        name, maker = name[1].strip() if name else "USB sound", text(dev + "/manufacturer") or "USB"
        own = f"usb-{ident}-{text(dev + '/serial') or os.path.basename(dev)}"  # the same in any socket if it has a number
        for side, part in re.findall(r"^(Playback|Capture):\n(.*?)(?=^\S|\Z)", stream, re.M | re.S):
            rates = [int(r) for l in re.findall(r"Rates: (.+)", part) for r in re.findall(r"\d+", l)]
            rate = 48000 if 48000 in rates or "continuous" in part or not rates else max([r for r in rates if r <= 48000] or [min(rates)])
            yield own + ("" if side == "Playback" else "-in"), name, maker, USB, side == "Playback", rate, f"plughw:CARD={text(c + '/id')}"


def screens():
    for s in sorted(glob.glob("/sys/class/drm/card*-HDMI-A-*/status")):
        if text(s) != "connected": continue
        try: e = open(s[:-6] + "edid", "rb").read()
        except OSError: e = b""
        if len(e) >= 256 and not any(e[i] == 2 and e[i + 3] & 0x40 for i in range(128, len(e), 128)): continue  # says it has no sound
        names = [e[i + 5:i + 18].split(b"\n")[0].decode("latin1").strip() for i in range(54, 126, 18) if e[i:i + 4] == b"\0\0\0\xfc"]
        n = int(s.split("HDMI-A-")[1].split("/")[0]) - 1
        name = names[0] if names and names[0] else f"HDMI {n + 1}"
        yield f"hdmi-{e[8:16].hex() or n}", name, "HDMI", HDMI, True, 48000, f"default:CARD=vc4hdmi{n}"


def bluetooth():
    try: t = subprocess.run(["bluealsa-cli", "list-pcms"], capture_output=True, text=True, timeout=5).stdout
    except (OSError, subprocess.TimeoutExpired): return
    for m in sorted(set(re.findall(r"dev_((?:[0-9A-F]{2}_){5}[0-9A-F]{2})/a2dp\S*/sink", t))):
        mac = m.replace("_", ":")
        try: name = re.search(r"Alias: (.+)", subprocess.run(["bluetoothctl", "info", mac], capture_output=True, text=True, timeout=5).stdout)
        except (OSError, subprocess.TimeoutExpired): name = None
        yield f"bt-{m}", name[1] if name else "Bluetooth speaker", "Bluetooth", BLUE, True, 48000, f"plug:'bluealsa:DEV={mac},PROFILE=a2dp'"


def fake():
    for i, name in enumerate(("USB Speaker One", "Lautsprecher Zwei")):
        if not os.path.exists(f"/tmp/no-{i}"): yield f"fake-{i}", name, "Test", (USB, HDMI)[i], True, (44100, 48000)[i], f"/tmp/sound-{i}.raw"
    if not os.path.exists("/tmp/no-2"): yield "fake-2-in", "Test Microphone", "Test", USB, False, 44100, "tone"


def devices():
    if FAKE: return list(fake())
    kinds = {"usb": [usb], "hdmi": [screens], "bluetooth": [bluetooth]}.get(WANT, [usb, bluetooth, screens])
    return [d for k in kinds for d in k()]


def reset(alsa):
    """A USB card that stalled when it was plugged in refuses to play until it is reset (seen with a small speaker)."""
    if not (m := re.search(r"plughw:CARD=(\w+)$", alsa)): return
    dev = os.path.realpath(f"/sys/class/sound/{os.path.basename(os.path.realpath('/proc/asound/' + m[1]))}/device/..")
    try:
        with open(f"/dev/bus/usb/{int(text(dev + '/busnum')):03}/{int(text(dev + '/devnum')):03}", "wb") as f: fcntl.ioctl(f, 0x5514)  # USBDEVFS_RESET
        say("reset", m[1])
    except (OSError, ValueError) as e: say("no reset:", e)


# ---- a sound device while it is used ----

class Card:
    def __init__(self, name, plays, rate):
        self.p, self.plays, self.rate, self.breaks = ctypes.c_void_p(), plays, rate, 0
        r = A.snd_pcm_open(ctypes.byref(self.p), name.encode(), 0 if plays else 1, 0)
        if r < 0: raise OSError(f"{name}: {A.snd_strerror(r).decode()}")
        r = A.snd_pcm_set_params(self.p, 2, 3, 2, rate, 1, int((BUFFER if plays else 0.06) * 1e6))  # S16_LE, one after the other, stereo
        if r < 0: self.close(); raise OSError(f"{name}: {A.snd_strerror(r).decode()}")
        if plays: self.begin()

    def begin(self):
        n = int(self.rate * CUSHION)
        A.snd_pcm_writei(self.p, bytes(n * 4), n)
        A.snd_pcm_start(self.p)

    def write(self, b):
        at = 0
        while at < len(b):
            n = A.snd_pcm_writei(self.p, b[at:], (len(b) - at) // 4)
            if n >= 0: at += n * 4
            elif A.snd_pcm_recover(self.p, int(n), 1) < 0: raise OSError(A.snd_strerror(int(n)).decode())
            else: self.breaks += 1; self.begin()  # it had run out

    def read(self):
        b = ctypes.create_string_buffer(self.rate // 200 * 4)
        n = A.snd_pcm_readi(self.p, b, self.rate // 200)  # 5 ms
        if n < 0:
            self.breaks += 1
            if A.snd_pcm_recover(self.p, int(n), 1) < 0: raise OSError(A.snd_strerror(int(n)).decode())
            return b""
        return b.raw[:n * 4]

    def ahead(self):
        d = ctypes.c_long()
        return d.value / self.rate if A.snd_pcm_delay(self.p, ctypes.byref(d)) == 0 else None

    def close(self): A.snd_pcm_close(self.p)


class FakeCard:
    """plays at 200 millionths faster than told, as a real card might"""
    def __init__(self, name, plays, rate):
        self.breaks = 0; self.f, self.rate, self.t, self.n = open(name, "ab") if plays else None, rate, time.monotonic(), rate * CUSHION

    def write(self, b): self.f.write(b); self.f.flush(); self.n += len(b) // 4
    def ahead(self): return self.n / self.rate - (time.monotonic() - self.t) * 1.0002

    def read(self):
        time.sleep(max(self.t + self.n / self.rate - time.monotonic() - CUSHION, 0)); n = self.rate // 200
        b = array.array("h", [v for i in range(n) for v in [8000 if int(self.n + i) // 50 % 2 else -8000] * 2]).tobytes()
        self.n += n; return b

    def close(self):
        if self.f: self.f.close()


class Link:
    def __init__(self):
        self.known, self.lists, self.lock, self.last = {}, [], threading.Lock(), None

    def number(self, own): return self.known.setdefault(own, len(self.known) + 1)

    def message(self, found):
        out = struct.pack("<2I", LIST, len(found))
        for own, name, maker, kind, plays, rate, _ in found:
            cut = lambda s, n: s.encode()[:n - 1].decode("utf-8", "ignore").encode()
            out += struct.pack("<5I12x64s128s64s", self.number(own), not plays, kind, rate, int(rate * CUSHION) if plays else 0,
                               cut(own, 64), cut(name, 128), cut(maker, 64))
        return out

    def tell(self, b, to=None):
        with self.lock:
            for s in [to] if to else list(self.lists):
                try: s.sendall(b)
                except OSError: self.lists = [x for x in self.lists if x is not s]

    def watch(self):
        while True:
            try: found = devices()[:16]
            except Exception as e: say("no list:", repr(e)); found = self.last or []
            if found != self.last:
                self.last = found
                for d in found: say("there is", d[1], "(plays)" if d[4] else "(records)", d[5], "Hz")
                if not found: say("no device")
                self.tell(self.message(found))
            time.sleep(2)

    def client(self, s):
        try:
            s.settimeout(5)
            magic, kind, number, rate = struct.unpack("<4I", s.recv(16, socket.MSG_WAITALL))
            s.settimeout(None)
            if magic != HELLO: return
            if kind == 0:
                with self.lock:
                    s.sendall(self.message(self.last or [])); self.lists.append(s)
                s.recv(1)  # until it goes
                return
            for own, name, _, _, plays, r, alsa in self.last or []:
                if self.known.get(own) == number and plays == (kind == 1) and r == rate: break
            else: return
            for i in range(10):  # the one before may still be closing it
                try: card = (FakeCard if FAKE else Card)(alsa, plays, rate); break
                except OSError as e:
                    why = e
                    if i == 1 and "Broken pipe" in str(e): reset(alsa)
                    time.sleep(.1 if i < 1 else .4)
            else: say("cannot be used:", why); return
            say(name, "starts")
            try: s.sendall(struct.pack("<I", READY)); (self.play if plays else self.record)(s, card, number)
            finally: card.close(); say(name, "ends,", card.breaks, "breaks", f"least {card.least * 1000:.0f} ms ahead" if getattr(card, "least", None) is not None else "")
        except (OSError, struct.error) as e:
            if e.args: say(e)
        finally:
            with self.lock: self.lists = [x for x in self.lists if x is not s]
            s.close()

    def play(self, s, card, number):
        """Keeps CUSHION of sound ahead: too much ahead, and macOS is told to go a little slower. 10 ms: 200 millionths."""
        mean, told, looked, rest = CUSHION, 0.0, time.monotonic(), b""
        while b := s.recv(1 << 14):
            b = rest + b
            whole = len(b) // 4 * 4
            rest = b[whole:]
            card.write(b[:whole])
            now, waiting = time.monotonic(), array.array("i", [0])
            ahead = card.ahead()
            if ahead is None: continue
            card.least = min(getattr(card, "least", ahead), ahead)
            fcntl.ioctl(s, termios.FIONREAD, waiting)
            mean += (ahead + waiting[0] / 4 / card.rate - mean) * .02
            if now - looked > 2:
                looked, ppm = now, max(-1000., min(1000., (CUSHION - mean) * 20000))
                if abs(ppm - told) > 3: told = ppm; self.tell(struct.pack("<2If", RATE, number, ppm))
                if os.environ.get("SOUND_LOG"): say(f"{mean * 1000:.1f} ms ahead, {ppm:.0f} millionths")

    def record(self, s, card, number):
        while True: s.sendall(card.read())

    def serve(self):
        os.makedirs(os.path.dirname(SOCKET), exist_ok=True)
        threading.Thread(target=self.watch, daemon=True).start()
        while True:
            if os.path.lexists(SOCKET): os.unlink(SOCKET)
            l = socket.socket(socket.AF_UNIX); l.bind(SOCKET); os.chmod(SOCKET, 0o600); l.listen(8); l.settimeout(3)
            ours = os.stat(SOCKET).st_ino
            while True:
                try: s, _ = l.accept(); threading.Thread(target=self.client, args=(s,), daemon=True).start()
                except TimeoutError:
                    try:
                        if os.stat(SOCKET).st_ino == ours: continue
                    except OSError: pass
                    l.close(); break  # somebody cleaned up the folder: a new one


if "--help" in sys.argv: sys.exit(__doc__)
if "--list" in sys.argv: [print(d) for d in devices()]; sys.exit()
if WANT != "off": Link().serve()
