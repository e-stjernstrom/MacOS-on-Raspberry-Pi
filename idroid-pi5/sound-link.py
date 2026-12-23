#!/usr/bin/env python3
"""Plays what macOS plays (ikernel's audio link, 127.0.0.1:27043: a 16-byte header, then PCM)
on a sound device of the Pi, through aplay. SOUND in /boot/firmware/idroid.txt chooses it:
  auto       a USB sound card or USB speaker, else a connected Bluetooth one, else HDMI
  usb, bluetooth, hdmi   only that kind;   off   no sound"""
import glob, os, re, select, socket, struct, subprocess, sys, time

WANT = os.environ.get("SOUND", "auto").strip().lower() or "auto"
KINDS = {"auto": ["usb", "bluetooth", "hdmi"]}.get(WANT, [WANT])


def usb():
    for c in sorted(glob.glob("/proc/asound/card[0-9]*")):
        if os.path.exists(c + "/usbid") and glob.glob(c + "/pcm*p"):  # it can play, not only record
            return "plughw:CARD=" + open(c + "/id").read().strip()


def bluetooth():
    try:
        t = subprocess.run(["bluealsa-cli", "list-pcms"], capture_output=True, text=True, timeout=5).stdout
    except (OSError, subprocess.TimeoutExpired):
        return None
    m = re.search(r"dev_((?:[0-9A-F]{2}_){5}[0-9A-F]{2})/a2dp\S*/sink", t)
    return m and f"bluealsa:DEV={m[1].replace('_', ':')},PROFILE=a2dp"


def hdmi():
    for e in sorted(glob.glob("/sys/class/drm/card*-HDMI-A-*/status")):
        if open(e).read().strip() == "connected":
            return f"default:CARD=vc4hdmi{int(e.split('HDMI-A-')[1].split('/')[0]) - 1}"


def choose():
    for k in KINDS:
        d = {"usb": usb, "bluetooth": bluetooth, "hdmi": hdmi}.get(k, lambda: None)()
        if d:
            return d


def recv(s, n):
    b = b""
    while len(b) < n:
        x = s.recv(n - len(b))
        if not x:
            raise OSError("closed")
        b += x
    return b


def session():
    with socket.create_connection(("127.0.0.1", 27043), 5) as s:
        s.settimeout(None)
        magic, rate, channels, bits = struct.unpack("<4I", recv(s, 16))
        if magic != 0x55414449 or bits != 16:
            raise OSError("not the audio link")
        device = play = None
        looked = 0.0
        try:
            while True:
                if time.monotonic() - looked > 3:  # plugged in, unplugged, or aplay gave up
                    looked = time.monotonic()
                    now = choose()
                    if now != device or (play and play.poll() is not None):
                        if play:
                            play.kill()
                            play.wait()
                        play, device = None, now
                        print("sound:", device or "no device", flush=True)
                        if device:
                            play = subprocess.Popen(["aplay", "-q", "-D", device, "-t", "raw", "-f", "S16_LE", "-r", str(rate),
                                                     "-c", str(channels), "--buffer-time=120000"], stdin=subprocess.PIPE)
                if not select.select([s], [], [], 1)[0]:
                    continue
                b = s.recv(1 << 16)
                if not b:
                    raise OSError("closed")
                if len(b) % (2 * channels):  # whole frames only, or left and right would swap
                    b += recv(s, 2 * channels - len(b) % (2 * channels))
                if play:
                    try:
                        play.stdin.write(b)
                        play.stdin.flush()
                    except OSError:
                        looked = 0.0
        finally:
            if play:
                play.kill()


if WANT == "off":
    sys.exit(0)
while True:
    try:
        session()
    except OSError:
        time.sleep(2)  # macOS's sound service is not up yet, or restarts
