#!/usr/bin/env python3
import argparse
import io
import json
import mmap
import os
import socket
import struct
import threading
import time
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlsplit
from PIL import Image

FRAME = 0x42464449
POWER = 0x57504449
TOUCH = 0x43544449
KEY   = 0x594B4449
WHEEL = 0x52434449

HTML_PAGE = """<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>macOS 27 on Raspberry Pi 5</title>
<style>
  * { box-sizing: border-box; }
  html, body {
    margin: 0; padding: 0; height: 100%; background: #0d0f14; color: #e5e7eb;
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif;
    overflow: hidden; user-select: none;
  }
  .wrap {
    height: 100%; display: flex; flex-direction: column; align-items: center;
    justify-content: center; gap: 8px; padding: 8px;
  }
  .bar {
    display: flex; flex-wrap: wrap; gap: 6px; align-items: center; justify-content: center;
    background: #171b24; border: 1px solid #2b3242; border-radius: 10px; padding: 6px 10px;
  }
  button {
    background: #232a3a; color: #f3f4f6; border: 1px solid #38435a; border-radius: 7px;
    padding: 6px 11px; font-size: 12px; cursor: pointer;
  }
  button:hover { background: #313b52; }
  button.primary { background: #2563eb; border-color: #3b82f6; }
  button.primary:hover { background: #1d4ed8; }
  .stage {
    position: relative; flex: 1; min-height: 0; display: flex;
    align-items: center; justify-content: center; width: 100%;
  }
  #screen {
    max-width: 100%; max-height: 100%; border-radius: 10px; background: #000;
    box-shadow: 0 12px 40px rgba(0,0,0,0.65); border: 1px solid #262c3a;
    cursor: crosshair;
  }
  .meta { font-size: 12px; color: #9ca3af; }
  .pill {
    font-size: 11px; padding: 3px 8px; border-radius: 999px;
    background: #1f2937; color: #93c5fd; border: 1px solid #374151;
  }
  .pill.locked { background: #064e3b; color: #6ee7b7; border-color: #059669; }
</style>
</head>
<body>
<div class="wrap">
  <div class="bar">
    <span id="lockPill" class="pill">Click screen to control mouse &amp; keyboard (Esc to unlock)</span>
    <button class="primary" onclick="spotlight()">Spotlight (⌘Space)</button>
    <button onclick="openTerminal()">Open Terminal</button>
    <button onclick="combo([0xE3, 0x14])">Quit App (⌘Q)</button>
    <button onclick="combo([0xE3, 0x1A])">Close Window (⌘W)</button>
    <button onclick="combo([0xE3, 0x2B])">Switch App (⌘Tab)</button>
    <button id="mode" onclick="setMode(!quick)"></button>
    <span id="meta" class="meta">Connecting...</span>
  </div>
  <div class="stage">
    <img id="screen" src="/frame.jpg" draggable="false" alt="macOS 27 Desktop">
  </div>
</div>
<script>
const img = document.getElementById('screen');
const metaEl = document.getElementById('meta');
const lockPill = document.getElementById('lockPill');

function post(path, body) {
  return fetch(path, {
    method: 'POST',
    headers: {'Content-Type': 'application/json'},
    body: JSON.stringify(body),
  }).catch(() => {});
}

// --- Zero-lag frame loop (~20-25 FPS) ---
// Sharp: the whole 2K picture. Smooth: half its width and height, made by the GPU, several times as often.
let quick = localStorage.getItem('quick') === '1', shownFrame = '';
function setMode(q) {
  quick = q; shownFrame = '';
  localStorage.setItem('quick', q ? '1' : '0');
  document.getElementById('mode').textContent = q ? 'Picture: Smooth (720p)' : 'Picture: Sharp (2K)';
}
setMode(quick);
let frameBusy = false;
async function pullFrame() {
  if (frameBusy) return;
  frameBusy = true;
  const ac = new AbortController();
  const tid = setTimeout(() => ac.abort(), 2500);
  try {
    const r = await fetch(`/frame.jpg?q=${quick ? 1 : 0}&have=${shownFrame}&t=${Date.now()}`, {cache: 'no-store', signal: ac.signal});
    if (r.status === 200) {
      shownFrame = r.headers.get('X-Frame') || '';
      const blob = await r.blob();
      const url = URL.createObjectURL(blob);
      const prev = img.dataset.objUrl;
      img.onload = () => { if (prev) URL.revokeObjectURL(prev); };
      img.dataset.objUrl = url;
      img.src = url;
    }
  } catch (_) {} finally {
    clearTimeout(tid);
    frameBusy = false;
    setTimeout(pullFrame, quick ? 5 : 65);
  }
}
pullFrame();

async function pollStatus() {
  try {
    const r = await fetch('/api/status');
    const s = await r.json();
    metaEl.textContent = `${s.width}x${s.height} | frame #${s.frames}`;
  } catch (_) {
    metaEl.textContent = 'Reconnecting...';
  }
  setTimeout(pollStatus, 1000);
}
pollStatus();

// --- Pointer Lock Mouse Control ---
let pendingDx = 0, pendingDy = 0, moveInFlight = false, moveTimer = null;
async function flushMove() {
  moveTimer = null;
  if (moveInFlight || (pendingDx === 0 && pendingDy === 0)) return;
  moveInFlight = true;
  const dx = pendingDx, dy = pendingDy;
  pendingDx = 0; pendingDy = 0;
  try {
    await fetch('/api/mouse', {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({action: 'move', dx, dy}),
    });
  } catch (_) {} finally {
    moveInFlight = false;
    if (pendingDx !== 0 || pendingDy !== 0) moveTimer = setTimeout(flushMove, 25);
  }
}

img.addEventListener('click', (e) => {
  if (document.pointerLockElement !== img) {
    img.requestPointerLock();
  }
});

document.addEventListener('pointerlockchange', () => {
  const locked = document.pointerLockElement === img;
  lockPill.className = locked ? 'pill locked' : 'pill';
  lockPill.textContent = locked
    ? 'Mouse & Keyboard CAPTURED (press Esc to release)'
    : 'Click screen to control mouse & keyboard (Esc to unlock)';
});

document.addEventListener('mousemove', (e) => {
  if (document.pointerLockElement !== img) return;
  pendingDx += e.movementX;
  pendingDy += e.movementY;
  if (!moveTimer) moveTimer = setTimeout(flushMove, 20);
});

document.addEventListener('mousedown', (e) => {
  if (document.pointerLockElement !== img) return;
  e.preventDefault();
  flushMove();
  if (e.button === 0) post('/api/mouse', {action: 'click', button: 1});
  else if (e.button === 2) post('/api/mouse', {action: 'click', button: 2});
});

document.addEventListener('contextmenu', (e) => {
  if (document.pointerLockElement === img || e.target === img) e.preventDefault();
});

document.addEventListener('wheel', (e) => {
  if (document.pointerLockElement !== img) return;
  e.preventDefault();
  post('/api/wheel', {dy: -e.deltaY * 0.03});
}, {passive: false});

// --- USB HID Keyboard Mapping (KeyboardEvent.code -> USB HID Usage Page 0x07) ---
const HID = {
  KeyA:0x04, KeyB:0x05, KeyC:0x06, KeyD:0x07, KeyE:0x08, KeyF:0x09, KeyG:0x0A, KeyH:0x0B,
  KeyI:0x0C, KeyJ:0x0D, KeyK:0x0E, KeyL:0x0F, KeyM:0x10, KeyN:0x11, KeyO:0x12, KeyP:0x13,
  KeyQ:0x14, KeyR:0x15, KeyS:0x16, KeyT:0x17, KeyU:0x18, KeyV:0x19, KeyW:0x1A, KeyX:0x1B,
  KeyY:0x1C, KeyZ:0x1D,
  Digit1:0x1E, Digit2:0x1F, Digit3:0x20, Digit4:0x21, Digit5:0x22,
  Digit6:0x23, Digit7:0x24, Digit8:0x25, Digit9:0x26, Digit0:0x27,
  Enter:0x28, Escape:0x29, Backspace:0x2A, Tab:0x2B, Space:0x2C,
  Minus:0x2D, Equal:0x2E, BracketLeft:0x2F, BracketRight:0x30, Backslash:0x31,
  Semicolon:0x33, Quote:0x34, Backquote:0x35, Comma:0x36, Period:0x37, Slash:0x38,
  CapsLock:0x39,
  F1:0x3A, F2:0x3B, F3:0x3C, F4:0x3D, F5:0x3E, F6:0x3F,
  F7:0x40, F8:0x41, F9:0x42, F10:0x43, F11:0x44, F12:0x45,
  Delete:0x4C, Home:0x4A, End:0x4D, PageUp:0x4B, PageDown:0x4E,
  ArrowRight:0x4F, ArrowLeft:0x50, ArrowDown:0x51, ArrowUp:0x52,
  ControlLeft:0xE0, ShiftLeft:0xE1, AltLeft:0xE2, MetaLeft:0xE3,
  ControlRight:0xE4, ShiftRight:0xE5, AltRight:0xE6, MetaRight:0xE7,
};

// Keys go one after the other: two requests at the same time may arrive in the wrong order. A key that is held when
// this page loses the keyboard (Esc, another window) is let go, or macOS would hold it for ever: Command, for one,
// turns the next letters into menu commands.
const held = new Set();
let keyLine = Promise.resolve();
function sendKey(usage, down) {
  if (down) held.add(usage); else held.delete(usage);
  keyLine = keyLine.then(() => post('/api/hidkey', {usage, down})).catch(() => {});
}
function letGo() { for (const u of [...held]) sendKey(u, 0); }

document.addEventListener('keydown', (e) => {
  if (document.pointerLockElement !== img) return;
  if (e.code === 'Escape') return; // let browser unlock pointer
  const u = HID[e.code];
  if (u !== undefined) {
    e.preventDefault();
    sendKey(u, 1);
  }
});
document.addEventListener('keyup', (e) => {
  const u = HID[e.code];
  if (u !== undefined && held.has(u)) {
    e.preventDefault();
    sendKey(u, 0);
  }
});
document.addEventListener('pointerlockchange', () => { if (document.pointerLockElement !== img) letGo(); });
window.addEventListener('blur', letGo);
document.addEventListener('visibilitychange', () => { if (document.hidden) letGo(); });

function combo(usages) { post('/api/combo', {usages}); }
function spotlight() { combo([0xE3, 0x2C]); }
function openTerminal() { post('/api/open_terminal', {}); }
</script>
</body>
</html>
"""

def recv_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError("closed")
        buf.extend(chunk)
    return bytes(buf)

class PanelBridge:
    def __init__(self, host, port):
        self.host = host
        self.port = port
        self.lock = threading.Lock()
        self.send_lock = threading.Lock()
        self.input_lock = threading.Lock()
        self.sock = None
        self.connected = False
        self.power = True
        self.width = 1280
        self.height = 800
        self.frames = 0
        self.jpeg = {}
        self.fb = self.fb_ino = self.fb_seq = None
        self.base = self.pointer = self.place = None
        self.moves = 0
        self.encoded = {}
        self.small = self.small_seq = None
        self.encoding = threading.Lock()
        self.wanted = 0.0     # until when somebody looks at the page
        self.told = None      # (connection, whether it sends pictures)
        self.fresh = threading.Condition(self.lock)
        threading.Thread(target=self._rest, daemon=True).start()
        threading.Thread(target=self._run, daemon=True).start()

    def _pictures(self, on):
        """Pictures cost macOS time, so they are asked for only while somebody looks."""
        s = self.sock
        if s is not None and self.told != (s, on):
            self.told = (s, on)
            self.send_raw(struct.pack("<5I", 0x504E4449, 0 if on else 2, 0, 0, 0))
            return True
        return False

    def _rest(self):
        while True:
            time.sleep(0.5)
            if time.monotonic() > self.wanted and self.base is not None:
                self._pictures(False)

    SHARED = "/opt/idroid/root/private/tmp/malum-gpu.fb"  # malum_gpu_proto.h: the picture, then struct mg_shown
    ROW, ROWS = 32768, 2304
    WANT = 32 + 32 * 20  # mg_shown.want

    def mapped(self):
        size = self.ROW * self.ROWS
        st = os.stat(self.SHARED)
        if st.st_size < size + 4096:
            return False
        if self.fb is None or self.fb_ino != st.st_ino:
            fd = os.open(self.SHARED, os.O_RDWR)
            try:
                self.fb, self.fb_ino = mmap.mmap(fd, st.st_size), st.st_ino
            finally:
                os.close(fd)
        return True

    SEQ = 32 + 32 * 20 + 32      # mg_shown.gpu_seq
    SMALL = 32 + 32 * 20 + 48    # mg_shown.want_small, small_w, small_h, small_seq, small_now
    SMALL_BYTES = 1280 * 1280 * 4

    def quick(self):
        """The small picture the GPU makes in v3d mode; False where there is none."""
        size = self.ROW * self.ROWS
        try:
            if not self.mapped() or len(self.fb) < size + 4096 + 2 * self.SMALL_BYTES:
                return False
            live, pid = struct.unpack("<2I", self.fb[size + 4:size + 12])
            if not live or not os.path.exists("/proc/%d" % pid):
                return False
            at = size + self.SMALL
            self.fb[at:at + 4] = struct.pack("<I", int(time.monotonic()) + 1)
            for _ in range(20):
                w, h, seq, now = struct.unpack("<4I", self.fb[at + 4:at + 20])
                if seq and seq == struct.unpack("<I", self.fb[size + self.SEQ:size + self.SEQ + 4])[0]:
                    break
                if seq and (self.fb_ino, seq) != self.small_seq:
                    break
                time.sleep(0.005)
            if not seq or not 0 < w <= 1280 or not 0 < h <= 1280 or now > 1:
                return False
            if self.small_seq != (self.fb_ino, seq):
                a = size + 4096 + now * self.SMALL_BYTES
                im = Image.frombuffer("RGB", (w, h), memoryview(self.fb)[a:a + w * h * 4], "raw", "BGRX", w * 4, 1).copy()
                full = struct.unpack("<2I", self.fb[size + 12:size + 20])
                with self.lock:
                    self.small = im
                    self.width, self.height = full
                    self.frames += 1
                self.small_seq = (self.fb_ino, seq)
            return True
        except OSError:
            return False

    def shared(self):
        """In v3d mode the picture is read where the GPU program leaves it, at no cost to macOS."""
        size = self.ROW * self.ROWS
        try:
            if not self.mapped():
                return False
            # the pixels are written only while somebody asks for them, and may be a moment behind
            self.fb[size + self.WANT:size + self.WANT + 4] = struct.pack("<I", int(time.monotonic()) + 1)
            for _ in range(40):
                if not struct.unpack("<I", self.fb[size + self.WANT + 4:size + self.WANT + 8])[0]:
                    break
                time.sleep(0.01)
            magic, live, pid, w, h, fmt, seq = struct.unpack("<7I", self.fb[size:size + 28])
            if magic != 0x4E574853 or not live or not 0 < w <= 4096 or not 0 < h <= self.ROWS or not os.path.exists("/proc/%d" % pid):
                return False
        except OSError:
            return False
        if self.fb_seq != (self.fb_ino, seq):
            im = Image.frombuffer("RGB", (w, h), memoryview(self.fb)[:self.ROW * h], "raw", "BGRX", self.ROW, 1).copy()
            with self.lock:
                self.width, self.height, self.base = w, h, im
                self.frames += 1
            self.fb_seq = (self.fb_ino, seq)
        return True

    def picture(self, small=False):
        with self.encoding:
            if small and self.quick():
                self._pictures(False)
                return self.encode(True)
            if self.shared():
                self._pictures(False)
                return self.encode(small)
        self.wanted = time.monotonic() + 5
        with self.lock:
            before = self.frames
        if self._pictures(True):
            with self.fresh:
                self.fresh.wait_for(lambda: self.frames != before, timeout=2)
        with self.encoding:
            return self.encode(small)

    def encode(self, small=False):
        with self.lock:
            now, im, ptr, place = (self.frames, self.moves), self.base, self.pointer, self.place
            full, half = (self.width, self.height), self.small
        if small:
            im = half if half is not None else im and im.resize((1280, max(1, im.height * 1280 // im.width)))
        if im is None:
            return None
        if now != self.encoded.get(small):
            if small and place and full[0]:
                k = im.width / full[0]
                place = (round(place[0] * k), round(place[1] * k), max(1, round(place[2] * k)), max(1, round(place[3] * k)))
            if ptr and place and place[2] and place[3]:
                im = im.copy()
                p = ptr if ptr.size == place[2:] else ptr.resize(place[2:])
                im.paste(p, place[:2], p)
            out = io.BytesIO()
            im.save(out, format="JPEG", quality=70 if small else 75)
            self.jpeg[small], self.encoded[small] = out.getvalue(), now
        return self.jpeg[small], "%d.%d" % now

    def _run(self):
        while True:
            s = None
            try:
                s = socket.create_connection((self.host, self.port), timeout=5)
                s.settimeout(None)
                s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                with self.lock:
                    self.sock = s
                    self.connected = True
                self.send_raw(struct.pack("<5I", 0x55434449, 1, 0, 0, 0))  # the mouse pointer too
                while True:
                    magic, a, b, c = struct.unpack("<4I", recv_exact(s, 16))
                    if magic == FRAME:
                        rgba = recv_exact(s, a * b * 4)
                        im = Image.frombuffer("RGBA", (a, b), rgba, "raw", "RGBA", 0, 1).convert("RGB")
                        with self.fresh:
                            self.width, self.height = a, b
                            self.base = im
                            self.frames += 1
                            self.fresh.notify_all()
                    elif magic == 0x42434449:
                        # its colours are already multiplied by its opacity ("RGBa")
                        im = Image.frombytes("RGBa", (a, b), recv_exact(s, a * b * 4)).convert("RGBA")
                        with self.lock:
                            self.pointer, self.moves = im, self.moves + 1
                    elif magic == 0x50434449:
                        x, y = struct.unpack("<hh", struct.pack("<I", a))
                        with self.lock:
                            self.place = (x, y, b & 0xffff, b >> 16) if c >> 31 else None
                            self.moves += 1
                    elif magic == POWER:
                        with self.lock:
                            self.power = bool(a)
            except Exception:
                with self.lock:
                    self.sock = None
                    self.connected = False
                if s:
                    try: s.close()
                    except Exception: pass
                time.sleep(1.0)

    def send_raw(self, data):
        with self.lock:
            s = self.sock
        if not s:
            return False
        try:
            with self.send_lock:
                s.sendall(data)
            return True
        except Exception:
            return False

    def _touch(self, phase, x, y, finger=0):
        return self.send_raw(struct.pack("<IIIff", TOUCH, finger, phase, float(x), float(y)))

    # A real mouse, not touches: macOS works through each touch as a gesture, and many of them freeze its desktop.
    def _pointer(self, buttons, dx=0.0, dy=0.0):
        self.send_raw(struct.pack("<IIIff", 0x54504449, buttons, 0, float(dx), float(dy)))

    def mouse_move(self, dx, dy):
        with self.input_lock:
            self._pointer(0, dx * 0.75, dy * 0.75)

    def mouse_click(self, button=1):
        with self.input_lock:
            self._pointer(2 if button == 2 else 1)
            time.sleep(0.03)
            self._pointer(0)

    def wheel(self, dy):
        with self.input_lock:
            self.send_raw(struct.pack("<IffII", WHEEL, float(dy), 0.0, 0, 0))

    def hid_key(self, usage, down):
        with self.input_lock:
            self.send_raw(struct.pack("<IIIII", KEY, 0x07, int(usage), 1 if down else 0, 0))

    def combo(self, usages):
        with self.input_lock:
            for u in usages:
                self.send_raw(struct.pack("<IIIII", KEY, 0x07, int(u), 1, 0))
                time.sleep(0.02)
            time.sleep(0.04)
            for u in reversed(usages):
                self.send_raw(struct.pack("<IIIII", KEY, 0x07, int(u), 0, 0))
                time.sleep(0.02)

    def open_terminal(self):
        # Cmd+Space -> type "Terminal" -> Enter
        self.combo([0xE3, 0x2C])
        time.sleep(0.4)
        for u in [0x17, 0x08, 0x15, 0x10, 0x0C, 0x11, 0x04, 0x0F]: # t e r m i n a l
            self.hid_key(u, 1); time.sleep(0.02); self.hid_key(u, 0); time.sleep(0.02)
        time.sleep(0.3)
        self.hid_key(0x28, 1); time.sleep(0.03); self.hid_key(0x28, 0)

def make_handler(bridge):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.0"
        def log_message(self, fmt, *args): pass

        def do_GET(self):
            if self.path in ("/", "/index.html"):
                body = HTML_PAGE.encode("utf-8")
                self.send_response(HTTPStatus.OK)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            elif self.path == "/api/status":
                with bridge.lock:
                    payload = json.dumps({
                        "connected": bridge.connected, "power": bridge.power,
                        "width": bridge.width, "height": bridge.height, "frames": bridge.frames,
                    }).encode("utf-8")
                self.send_response(HTTPStatus.OK)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)
            elif self.path.startswith("/frame.jpg"):
                ask = parse_qs(urlsplit(self.path).query)
                small, have = ask.get("q") == ["1"], ask.get("have", [""])[0]
                end = time.monotonic() + 0.4
                while True:  # a picture the page has already is not sent again
                    got = bridge.picture(small)
                    if not got or got[1] != have or time.monotonic() > end:
                        break
                    time.sleep(0.01)
                if not got:
                    self.send_error(HTTPStatus.SERVICE_UNAVAILABLE, "no frame yet")
                    return
                jpg, number = got
                if number == have:
                    self.send_response(HTTPStatus.NO_CONTENT)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                self.send_response(HTTPStatus.OK)
                self.send_header("Content-Type", "image/jpeg")
                self.send_header("Cache-Control", "no-store")
                self.send_header("X-Frame", number)
                self.send_header("Content-Length", str(len(jpg)))
                self.end_headers()
                self.wfile.write(jpg)
            else:
                self.send_error(HTTPStatus.NOT_FOUND)

        def do_POST(self):
            n = int(self.headers.get("Content-Length", "0"))
            raw = self.rfile.read(n) if n > 0 else b"{}"
            try:
                data = json.loads(raw.decode("utf-8"))
            except Exception:
                self.send_error(HTTPStatus.BAD_REQUEST)
                return
            if self.path == "/api/mouse":
                act = data.get("action")
                if act == "move":
                    bridge.mouse_move(float(data.get("dx", 0)), float(data.get("dy", 0)))
                elif act == "click":
                    bridge.mouse_click(int(data.get("button", 1)))
            elif self.path == "/api/wheel":
                bridge.wheel(float(data.get("dy", 0)))
            elif self.path == "/api/hidkey":
                bridge.hid_key(int(data.get("usage", 0)), int(data.get("down", 0)))
            elif self.path == "/api/combo":
                bridge.combo(data.get("usages", []))
            elif self.path == "/api/open_terminal":
                threading.Thread(target=bridge.open_terminal, daemon=True).start()
            else:
                self.send_error(HTTPStatus.NOT_FOUND)
                return
            self.send_response(HTTPStatus.NO_CONTENT)
            self.send_header("Content-Length", "0")
            self.end_headers()
    return Handler

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--panel-host", default="127.0.0.1")
    ap.add_argument("--panel-port", type=int, default=27042)
    ap.add_argument("--listen-host", default="0.0.0.0")
    ap.add_argument("--listen-port", type=int, default=8081)
    args = ap.parse_args()
    bridge = PanelBridge(args.panel_host, args.panel_port)
    srv = ThreadingHTTPServer((args.listen_host, args.listen_port), make_handler(bridge))
    print(f"[mac-web-panel] listening on http://{args.listen_host}:{args.listen_port}", flush=True)
    srv.serve_forever()

if __name__ == "__main__":
    main()
