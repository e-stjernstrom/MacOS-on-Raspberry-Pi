#!/usr/bin/env bash
set -euo pipefail

# GPU_MODE:
#   hybrid   (default) - Hardware V3D 7.1.7 (/dev/dri/renderD128) for compatible Metal 3D/compute
#                        workloads (MALUM_METAL_APP=1) + reims-graphics (llvmpipe) CPU fallback for
#                        WindowServer/apps requiring shaderInt64 & 196K bindless descriptors.
#   v3d                - Experimental full WindowServer on hardware V3D 7.1.7 via malum_gpud.
#   llvmpipe           - CPU-only reims-graphics (llvmpipe).
# Both come from /boot/firmware/idroid.txt; an editor on Windows may leave a CR at the end.
REFRESH="${REFRESH:-60}"; REFRESH="${REFRESH%$'\r'}"  # pictures a second macOS aims for
[[ "$REFRESH" =~ ^(30|60)$ ]] || REFRESH=60
GPU_MODE="${GPU_MODE:-hybrid}"; GPU_MODE="${GPU_MODE%$'\r'}"
SCREEN="${SCREEN:-2560x1440@220}"; SCREEN="${SCREEN%$'\r'}"
[[ "$SCREEN" =~ ^[0-9]{3,4}x[0-9]{3,4}(@[0-9]{3})?$ ]] || { echo "bad SCREEN '$SCREEN', using 1920x1080@160"; SCREEN=1920x1080@160; }

# macOS's Wi-Fi menu works the Pi's own Wi-Fi through wifi-link.py and NetworkManager. WIFI=0 in idroid.txt: only the ready
# connection, shown as Ethernet; the same where there is no wireless card or no NetworkManager.
WIFI="${WIFI:-1}"; WIFI="${WIFI%$'\r'}"
card() { ls -d /sys/class/net/*/wireless >/dev/null 2>&1; }
if [ "$WIFI" != 0 ] && systemctl -q is-enabled NetworkManager; then for i in $(seq 16); do card && break; sleep .5; done; fi  # early in the boot
if [ "$WIFI" != 0 ] && { ! card || ! systemctl -q is-enabled NetworkManager; }; then WIFI=0; echo "wifi: no card or no NetworkManager"; fi
MACOS_DHCP="${MACOS_DHCP:-1}"
# an ikernel that does not answer macOS's question for an address: the old way, a written address and Ethernet
grep -aq "macOS asked for an address" /usr/local/bin/ikernel || { WIFI=0; MACOS_DHCP=0; }
export WIFI MACOS_DHCP
pkill -f '^python3 /opt/idroid/wifi-link.py' 2>/dev/null || true
pkill -f 'bash -c.*malum_gpud' 2>/dev/null || true  # the restart loops first
pkill -f 'bash -c.*gpu-host ended' 2>/dev/null || true
pkill -f 'bash -c.*video-link ended' 2>/dev/null || true
for p in /proc/[0-9]*; do
  exe=$(readlink -f "$p/exe" 2>/dev/null || true)
  case "$exe" in
    /usr/local/bin/ikernel*|/opt/idroid/gpu/bin/gpu-host*|/opt/idroid/gpu-host*|/opt/idroid/malum_gpud*|/opt/idroid/video-link*)
      kill -9 "${p#/proc/}" 2>/dev/null || true
      ;;
  esac
done
if [ -f /opt/idroid/web-panel.pid ]; then
  kill -9 "$(cat /opt/idroid/web-panel.pid)" 2>/dev/null || true
  rm -f /opt/idroid/web-panel.pid
fi
rm -f /opt/idroid/ikernel.reboot /tmp/idroid-gpu.sock /opt/idroid/root/private/tmp/malum-gpu.*
sleep 1

mkdir -p "/opt/idroid/root/System/Library/Desktop Pictures/Solid Colors"
python3 - << "PYEOF"
from PIL import Image
p = "/opt/idroid/root/System/Library/Desktop Pictures/Solid Colors/Solid Gray Dark.png"
Image.new("RGB", (64, 64), (30, 40, 60)).save(p)
PYEOF

# Memory. macOS's own pages compress to about a fifth, so 4 GB more of compressed memory cost some 800 MB when full, and
# nearly nothing has to go to the swap file on the card, which is what made everything wait.
if [ -e /sys/class/zram-control/hot_add ] && [ ! -e /dev/zram1 ]; then
  if n=$(cat /sys/class/zram-control/hot_add) && echo lz4 > /sys/block/zram$n/comp_algorithm && echo 4G > /sys/block/zram$n/disksize; then
    mkswap /dev/zram$n >/dev/null && swapon -p 90 /dev/zram$n && echo "memory: zram$n added" || echo "memory: no more compressed memory"
  fi
fi
echo 150 > /proc/sys/vm/swappiness; echo 0 > /proc/sys/vm/page-cluster; echo 60 > /proc/sys/vm/watermark_scale_factor
# What macOS's programs share lives in files; in memory instead of on the card. They are of no use after a stop.
SHM=/opt/idroid/.ikernel-shm; mkdir -p $SHM
if ! mountpoint -q $SHM; then rm -rf "${SHM:?}"/*; mount -t tmpfs -o size=3G,mode=755 idroid-shm $SHM || echo "memory: shared files stay on the card"; fi

# macOS gets the Pi's network address; Wi-Fi may still be connecting, so wait for it a little
python3 /opt/idroid/set-network.py /opt/idroid/root 20 || true
# the account may change the system's settings and use sudo, with its own password (once: System Settings can take that away again)
[ -f /opt/idroid/mac-admin.py ] && { python3 /opt/idroid/mac-admin.py /opt/idroid/root /opt/idroid/mac-admin.done || true; }

# The Apple menu and the program's menus are drawn by MenuBarAgent, which launchd starts only with this switch on
# (iDroid's preparation turns it off). MENU_AGENT=0 in idroid.txt: off again.
MENU_AGENT="${MENU_AGENT:-1}"; MENU_AGENT="${MENU_AGENT%$'\r'}"
python3 - "$MENU_AGENT" << "PYEOF" || true
import os, plistlib, sys
p = "/opt/idroid/root/Library/Preferences/FeatureFlags/Domain/MenuBar.plist"
want = {"MenuBarQFA": {"Enabled": sys.argv[1] != "0"}}
try:
    have = plistlib.load(open(p, "rb"))
except Exception:
    have = None
if have != want:
    with open(p + ".new", "wb") as f:
        plistlib.dump(want, f)
    os.chmod(p + ".new", 0o644)
    os.replace(p + ".new", p)
PYEOF

R=/opt/idroid/root

# Newer kernels give every machine its own serial number and identifier. macOS keeps settings and keychains under that
# identifier: a system set up before keeps the one it was set up with (once; a new system gets its own).
ID=$R/private/var/db/idroid/device-identity
if [ ! -e /opt/idroid/identity.kept ] && ls -d "$R"/Users/*/Library/Keychains/6B0E3C9A-1D27-4F2A-9C11-D27A00000001 >/dev/null 2>&1; then
  mkdir -p "${ID%/*}"
  printf '%s\n' serial=C02MAC00IDRD mlb=C07D27000000000AB uuid=6B0E3C9A-1D27-4F2A-9C11-D27A00000001 ecid=001A2B3C4D5E7001 \
    mac_wifi=02:D2:7A:00:00:01 mac_bt=02:D2:7A:00:00:02 mac_eth=02:D2:7A:00:00:03 > "$ID"
fi
touch /opt/idroid/identity.kept

# The table of macOS's devices (disks, screen, battery) is made by fwprep, and each ikernel needs the one of its time: with the
# wrong one macOS finds its disks not mounted and asks for a restart again and again. A newer ikernel names the disks disk1 and
# disk2. The first table is kept, so an older ikernel can be put back.
T=$R/System/Library/Caches/idroid; K=/opt/idroid/registry.first
if grep -aqF /dev/disk2s3 /usr/local/bin/ikernel; then
  [ -d $K ] || cp -a $T $K
  [ -x /opt/idroid/fwprep ] && /opt/idroid/fwprep registry -root $R
elif [ -d $K ] && ! cmp -s $K/registry.version $T/registry.version; then
  rm -rf $T && cp -a $K $T && echo "registry: the first one is back, for this older ikernel"
fi
export WIFI="${WIFI:-1}"
# Programs that were made unrunnable (mode 000) but kept their entry in launchd's list: whoever asks one of them waits for
# ever, Finder's icon thread for one. What Finder needs runs again; the others leave the list, so asking fails at once.
python3 - $R << 'PYEOF' || echo "services: the list could not be changed"
import os, plistlib, shutil, sys
root = sys.argv[1]
RUN = ("System/Library/Frameworks/QuickLookThumbnailing.framework/Support/com.apple.quicklook.ThumbnailsAgent",
       "System/Library/Frameworks/QuickLook.framework/Versions/A/Resources/quicklookd.app/Contents/MacOS/quicklookd",
       "System/Library/Frameworks/QuickLookUI.framework/Versions/A/XPCServices/QuickLookUIService.xpc/Contents/MacOS/QuickLookUIService",
       "System/Library/Frameworks/FileProvider.framework/Support/fileproviderd",
       "System/Library/PrivateFrameworks/DoNotDisturbServer.framework/Support/donotdisturbd",
       "System/Library/CoreServices/WiFiAgent.app/Contents/MacOS/WiFiAgent")
for r in RUN:
    f = os.path.join(root, r)
    if os.path.isfile(f): os.chmod(f, 0o755)
WIFI = os.environ.get("WIFI", "1") != "0"
DROP = (*(() if WIFI else ("com.apple.wifi.WiFiAgent", "com.apple.airportd")), "com.apple.studentd", "com.apple.wifip2pd", "com.apple.duetexpertd",
        "com.apple.calaccessd", "com.apple.mediaremoted", "com.apple.siriactionsd", "dev.idroid.front",
        # (not com.apple.BTServer.cloudpairing: the sound program audiomxd asks for it without a pause when it is missing)
        # some 30 MB each for things this machine has not: Game Center (its sign-in page also covers the board of Chess),
        # hearing aids, ultra-wideband, places, statistics, Siri's language models
        "com.apple.gamed", "com.apple.gamesaved", "com.apple.GameOverlayUI", "com.apple.accessibility.heard", "com.apple.milod",
        "com.apple.jetpackassetd", "com.apple.nearbyd", "com.apple.intelligentroutingd", "com.apple.inputanalyticsd",
        "com.apple.audioanalyticsd", "com.apple.rtcreportingd", "com.apple.adid",
        "com.apple.naturallanguaged", "com.apple.liveactivitiesd")
p = os.path.join(root, "System/Library/xpc/launchd.plist")
d = plistlib.load(open(p, "rb")); jobs = d["LaunchDaemons"]
gone = [k for k, j in jobs.items() if j.get("Label") in DROP]
for k in gone: del jobs[k]
# Jobs that were left out although others ask for them again and again: coreauthd asks for biometrickitd without a pause
# sysextd: programs with a system extension (firewalls, VPNs) ask for it; it starts only when asked, so it costs nothing before
# airportd is macOS's Wi-Fi service, WiFiAgent its menu's helper: it looks for networks and shows the password window
BACK = {"LaunchDaemons": ("com.apple.biometrickitd", "com.apple.sysextd", *(("com.apple.airportd",) if WIFI else ())),
        "LaunchAgents": ("com.apple.wifi.WiFiAgent",) if WIFI else ()}
back = 0
for folder, labels in BACK.items():
    for l in labels:
        k = f"/System/Library/{folder}/{l}.plist"; o = os.path.join(root, f"System/Library/{folder}.orig/{l}.plist")
        if k in jobs or not os.path.isfile(o): continue
        jobs[k] = plistlib.load(open(o, "rb")); shutil.copy(o, root + k); back += 1
# After login no program is the active one, and the menu bar shows only when one is: Finder is made active once.
# A Dock that starts while the Pi is still busy with the login draws itself as glass: no grey background and no dots under the
# programs that run, although "Reduce transparency" is on. One that starts later is right. What it misses at first is not known
# yet, so it is started once more when the Pi's GPU program has all its shaders (the file settled, below). DOCK_AGAIN=0 leaves it.
AGAIN = "" if os.environ.get("DOCK_AGAIN") == "0" else "; i=0; while [ $i -lt 180 ] && ! [ -e /private/tmp/idroid-settled ]; do i=$((i+1)); sleep 1; done; /usr/bin/killall Dock"
k = "/System/Library/LaunchAgents/dev.idroid.activate.plist"
job = {"Label": "dev.idroid.activate", "RunAtLoad": True, "LimitLoadToSessionType": "Aqua", "ProgramArguments": ["/bin/sh", "-c",
       "i=0; while [ $i -lt 60 ]; do i=$((i+1)); if /usr/bin/lsappinfo list | /usr/bin/grep -q com.apple.finder; then /usr/bin/open -b com.apple.finder && break; fi; sleep 1; done" + AGAIN]}
if jobs.get(k) != job:
    jobs[k] = job; back += 1
    with open(root + k, "wb") as f: plistlib.dump(job, f)
    os.chmod(root + k, 0o644)
# With the file /tmp/macos-diag on the Pi (one job label a line) these programs write their own log lines to /private/tmp/diag-LABEL.log
try: look = set(open("/tmp/macos-diag").read().split())
except OSError: look = set()
for k, j in jobs.items():
    l = j.get("Label", ""); e = j.get("EnvironmentVariables") or {}; have = "OS_ACTIVITY_MODE" in e
    if (l in look) == have: continue
    if l in look: j["EnvironmentVariables"] = {**e, "OS_ACTIVITY_DT_MODE": "YES", "OS_ACTIVITY_MODE": "debug"}; j["StandardErrorPath"] = f"/private/tmp/diag-{l}.log"
    else: e.pop("OS_ACTIVITY_DT_MODE", None); e.pop("OS_ACTIVITY_MODE", None); j["EnvironmentVariables"] = e; j.pop("StandardErrorPath", None)
    with open(root + k, "wb") as f: plistlib.dump(j, f)
    os.chmod(root + k, 0o644); back += 1
if back: print("services:", back, "came back or are new")
if gone or back:
    mode = os.stat(p).st_mode & 0o7777
    with open(p + ".new", "wb") as f: plistlib.dump(d, f, fmt=plistlib.FMT_BINARY)
    os.chmod(p + ".new", mode); os.replace(p + ".new", p)
# launchd also takes jobs from the folders themselves: the files of the dropped ones move aside
moved = 0
for folder in ("LaunchAgents", "LaunchDaemons"):
    base = os.path.join(root, "System/Library", folder); off = base + ".off"; os.makedirs(off, exist_ok=True)
    for n in os.listdir(base):
        try: label = plistlib.load(open(os.path.join(base, n), "rb")).get("Label")
        except Exception: continue
        if label in DROP: os.replace(os.path.join(base, n), os.path.join(off, n)); moved += 1
    for n in os.listdir(off):  # and back when it is not to be dropped any more
        try: label = plistlib.load(open(os.path.join(off, n), "rb")).get("Label")
        except Exception: continue
        if label not in DROP: os.replace(os.path.join(off, n), os.path.join(base, n)); print("services: back again:", label)
# Siri's word index: without this helper the menu bar program and loginwindow wait for its answer for ever, so it stays
x = os.path.join(root, "System/Library/PrivateFrameworks/CascadeSets.framework/Versions/A/XPCServices")
if os.path.isdir(x + ".off/SetStoreUpdateService.xpc") and not os.path.exists(x + "/SetStoreUpdateService.xpc"):
    os.makedirs(x, exist_ok=True); os.replace(x + ".off/SetStoreUpdateService.xpc", x + "/SetStoreUpdateService.xpc"); print("services: word index back")
for f in ("System/Library/LaunchAgents/dev.idroid.front.plist", "private/var/idroid-front.sh"):  # of an earlier version
    if os.path.exists(os.path.join(root, f)): os.remove(os.path.join(root, f))
print("services:", len(gone), "left the list,", moved, "files moved aside,", len(jobs), "stay")
PYEOF

# loginwindow waits 60 s for WindowServer to say that all restored programs are there, which never comes here; control centre,
# input menu and login items start only after that. 8 s instead: Finder is there after about 4. The original stays as .orig.
python3 - $R/System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow << 'PYEOF' || echo "loginwindow: not changed"
import os, shutil, struct, sys
p = sys.argv[1]; b = open(p, "rb").read()
# mov x8, #60.0; fmov d0, x8; mov x2, x19 (as in registerForPersistenceAllAppsNotificationAndSetTimer)
code = lambda top: struct.pack("<3I", 0xD2E00008 | top << 5, 0x9E670100, 0xAA1303E2)
n = b.count(code(0x404E))
if n == 2:   # one for each of the two processor kinds in the file
    st = os.stat(p)
    if not os.path.exists(p + ".orig"): shutil.copy2(p, p + ".orig")
    with open(p + ".new", "wb") as f: f.write(b.replace(code(0x404E), code(0x4020)))
    os.chmod(p + ".new", st.st_mode & 0o7777); os.chown(p + ".new", st.st_uid, st.st_gid); os.replace(p + ".new", p)
    print("loginwindow: waits 8 s instead of 60")
elif b.count(code(0x4020)) != 2: print("loginwindow: the place was not found", n)
PYEOF

# CoreFoundation and others check their own objects with PACGA, an instruction the Pi 5's processor has not: each one was a
# trap that ikernel answered, twice for every look at an object. An ikernel that knows the plain form of it ("plain PACGA 1")
# gets it in the system libraries too, in place; with any other ikernel the original instructions come back.
# (macOS's guard against damaged objects gets weaker by it: the code is no longer secret. PLAIN_CHECKS=0 in idroid.txt: off.)
PLAIN_CHECKS="${PLAIN_CHECKS:-1}"; PLAIN_CHECKS="${PLAIN_CHECKS%$'\r'}"
python3 - $R /usr/local/bin/ikernel /opt/idroid/plain-checks.json "$PLAIN_CHECKS" << 'PYEOF' || echo "checks: the system libraries could not be changed"
import json, mmap, os, re, struct, sys
root, kernel, note, on = sys.argv[1:5]
cache = root + "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e"
want = on != "0" and b"plain PACGA 1" in open(kernel, "rb").read() and "crc32" in open("/proc/cpuinfo").read()
have = json.load(open(note)) if os.path.exists(note) else None
def put(words, new):
    files = {}
    for f, off, a, b in words: files.setdefault(f, []).append((off, a, b))
    n = 0
    for f, l in files.items():
        fd = os.open(cache + f, os.O_RDWR)
        for off, a, b in l:
            now, to = struct.unpack("<I", os.pread(fd, 4, off))[0], b if new else a
            if now == to: continue
            if now != (a if new else b): raise SystemExit(f"checks: {f} {off:#x} is {now:#x}, not touched")
            os.pwrite(fd, struct.pack("<I", to), off); n += 1
        os.fsync(fd); os.close(fd)
    return n
if have:
    n = put(have, want)
    if n: print("checks:", n, "instructions", "plain" if want else "as they were")
    raise SystemExit
if not want: raise SystemExit
maps, main = [], open(cache, "rb").read()
for f in [""] + [n[len("dyld_shared_cache_arm64e"):] for n in sorted(os.listdir(os.path.dirname(cache))) if re.fullmatch(r"dyld_shared_cache_arm64e\.\d+", n)]:
    h = open(cache + f, "rb").read(4096); o, k = struct.unpack_from("<II", h, 16)
    for i in range(k):
        a, s, fo, _, prot = struct.unpack_from("<QQQII", h, o + 32 * i)
        if prot & 4: maps.append((a, s, fo, f))
io, ic = struct.unpack_from("<II", main, 0x1C0); words = []; opened = {}
NAMES = ("libobjc.A.dylib", "CoreFoundation", "Foundation", "CoreGraphics", "JavaScriptCore", "libsystem_trace.dylib")
for i in range(ic):
    addr, _, _, po, _ = struct.unpack_from("<QQQII", main, io + 32 * i); path = main[po:main.index(b"\0", po)].decode()
    name = path.split("/")[-1]
    if name not in NAMES or "/iOSSupport/" in path: continue
    a, s, fo, f = next(m for m in maps if m[0] <= addr < m[0] + m[1])
    if f not in opened: opened[f] = mmap.mmap(os.open(cache + f, os.O_RDONLY), 0, prot=mmap.PROT_READ)
    b = opened[f]; p = fo + addr - a; n = struct.unpack_from("<I", b, p + 16)[0]; q = p + 32
    for _ in range(n):
        c, l = struct.unpack_from("<II", b, q)
        if c == 0x19:
            for j in range(struct.unpack_from("<I", b, q + 64)[0]):
                t = q + 72 + 80 * j; va, vs = struct.unpack_from("<QQ", b, t + 32); fl = struct.unpack_from("<I", b, t + 64)[0]
                if not fl & 0x80000400: continue
                m2 = next((m for m in maps if m[0] <= va < m[0] + m[1]), None)
                if not m2: continue
                if m2[3] not in opened: opened[m2[3]] = mmap.mmap(os.open(cache + m2[3], os.O_RDONLY), 0, prot=mmap.PROT_READ)
                d = opened[m2[3]]; x0 = m2[2] + va - m2[0]; sec = d[x0:x0 + vs]
                at = [m.start() for m in re.finditer(rb"(?s)(?=.[\x30-\x33][\xc0-\xdf]\x9a)", sec) if m.start() % 4 == 0]
                if not at: continue
                w = lambda o: struct.unpack_from("<I", sec, o)[0]
                if name == "libobjc.A.dylib":   # one function, the hash of a class's name: CRC-32 makes a good one
                    if len(at) != 4 or w(at[-1] + 4) != 0xD360FD00: print("checks: libobjc is not as expected, left"); continue
                    words += [(m2[3], x0 + o, w(o), 0x9AC05C00 | w(o) & 0x1F03FF) for o in at] + [(m2[3], x0 + at[-1] + 4, 0xD360FD00, 0x2A0803E0)]
                    continue
                for o in at:
                    u = w(o); rm, rn, rd = u >> 16 & 31, u >> 5 & 31, u & 31
                    # Foundation's hash of a value folds the code (orr x, a, b, lsr #32): it stays a trap with a real hash
                    fold = any((w(o + 4 * z) & 0xFFE0FC00) == 0xAA408000 for z in range(1, 6) if o + 4 * z + 4 <= len(sec))
                    words.append((m2[3], x0 + o, u, 0x8000 | rm << 10 | rn << 5 | rd if fold else 0xCA008000 | rn << 16 | rm << 5 | rd)) if rm != 31 or fold else None
        q += l
with open(note + ".new", "w") as f: json.dump(words, f); f.flush(); os.fsync(f.fileno())
os.replace(note + ".new", note)
print("checks:", put(words, True), "of", len(words), "instructions in the system libraries are plain now")
PYEOF

# WebKit writes an instruction the Pi 5 has not into the code it makes from JavaScript (pages stayed white; with ikernel doing it
# in software, loops ran 200 times slower). WEBKIT_PLAIN=off in idroid.txt puts the original back.
WEBKIT_PLAIN="${WEBKIT_PLAIN:-on}"; WEBKIT_PLAIN="${WEBKIT_PLAIN%$'\r'}"
[ -f /opt/idroid/webkit-plain.py ] && { python3 /opt/idroid/webkit-plain.py $R /opt/idroid/webkit-plain.json "$WEBKIT_PLAIN" || echo "webkit: not changed"; }

# New Finder windows open the home folder: "Recents" asks the search index, which is off here, and never ends loading.
python3 - $R << 'PYEOF' || echo "finder: the setting could not be changed"
import os, plistlib, sys
for u in os.listdir(sys.argv[1] + "/Users"):
    h = f"{sys.argv[1]}/Users/{u}/Library/Preferences"; p = h + "/com.apple.finder.plist"
    if u == "Shared" or not os.path.isdir(h): continue
    try: d = plistlib.load(open(p, "rb"))
    except FileNotFoundError: d = {}
    if "NewWindowTarget" in d: continue
    d["NewWindowTarget"] = "PfHm"; d["NewWindowTargetPath"] = f"file:///Users/{u}/"; st = os.stat(h)
    with open(p + ".new", "wb") as f: plistlib.dump(d, f, fmt=plistlib.FMT_BINARY)
    os.chown(p + ".new", st.st_uid, st.st_gid); os.chmod(p + ".new", 0o600); os.replace(p + ".new", p); print("finder: new windows open home for", u)
PYEOF

# v3d needs the Pi's GPU and three files; without them the desktop is drawn by the CPU as in hybrid.
LIB=/opt/idroid/root/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib
if [ "$GPU_MODE" = "v3d" ]; then
  for f in /opt/idroid/malum_gpud /opt/idroid/quartzcore.manifest /dev/dri/renderD128 "$LIB"; do
    [ -e "$f" ] || { echo "v3d: $f is missing, using hybrid"; GPU_MODE=hybrid; }
  done
fi
if [ "$GPU_MODE" = "v3d" ]; then
  mkdir -p /opt/idroid/shader-cache
  : > /opt/idroid/malum_gpud.log
  # for finding drawing mistakes: with this file there, what macOS draws is kept for replaying
  if [ -e /opt/idroid/record ]; then export MALUM_RECORD=/opt/idroid/stream.bin; fi
  # first takes wrong entries out of the list: malum_gpud would leave out their draws for good
  pkill -f learn-shaders.py || true
  python3 /opt/idroid/learn-shaders.py /opt/idroid/root/private/tmp/malum_shaders /opt/idroid/shader-constants.json \
    /opt/idroid/quartzcore.manifest --once --lib "$LIB" || true
  # started before macOS, so that its shaders are ready early; started again if it ever stops
  MESA_SHADER_CACHE_DIR=/opt/idroid/shader-cache setsid bash -c '
    for n in 1 2 3 4 5; do /opt/idroid/malum_gpud "$0" /opt/idroid/quartzcore.manifest; echo "malum_gpud ended ($?), start $n"; sleep 1; done
  ' "$LIB" </dev/null >>/opt/idroid/malum_gpud.log 2>&1 &
  # adds the shaders macOS makes later (a new window, a menu) to the list malum_gpud draws with
  pkill -f learn-shaders.py || true
  setsid python3 /opt/idroid/learn-shaders.py /opt/idroid/root/private/tmp/malum_shaders /opt/idroid/shader-constants.json \
    /opt/idroid/quartzcore.manifest --lib "$LIB" </dev/null >/opt/idroid/learn-shaders.log 2>&1 &
  sleep 3
  if ! grep -q "^listening" /opt/idroid/malum_gpud.log; then
    echo "v3d: the GPU program did not start (see malum_gpud.log), using hybrid"
    pkill -f "malum_gpud" || true
    GPU_MODE=hybrid
  fi
fi

# Sound: the driver that shows each sound device of the Pi in macOS, and the service at its other end
D=$R/Library/Audio/Plug-Ins/HAL/iDroidAudio.driver/Contents/MacOS/iDroidAudio
[ -f /opt/idroid/iDroidAudio ] && [ -f "$D" ] && ! cmp -s /opt/idroid/iDroidAudio "$D" && install -m 755 /opt/idroid/iDroidAudio "$D" && echo "sound: driver installed"
systemctl --no-block try-restart idroid-sound.service 2>/dev/null || true
NET=()
if [ "$WIFI" != 0 ]; then  # ikernel makes the socket; only root may use it, for passwords pass through
  install -d -m 700 /run/idroid; rm -f /run/idroid/wifi.sock; NET=(--wifi-socket /run/idroid/wifi.sock)
  setsid python3 /opt/idroid/wifi-link.py /run/idroid/wifi.sock </dev/null >/opt/idroid/wifi-link.log 2>&1 &
fi
if [ "$GPU_MODE" = "v3d" ]; then
  setsid python3 /opt/idroid/mac-web-panel.py \
    --panel-host 127.0.0.1 --panel-port 27042 \
    --listen-host 0.0.0.0 --listen-port 8081 \
    </dev/null >/opt/idroid/web-panel.log 2>&1 &
  echo $! > /opt/idroid/web-panel.pid

  # The plug-in of the Pi's GPU serves WindowServer alone. A program with Metal of its own gets iDroid's complete Metal:
  # reims-graphics in the program -> gpu-host -> Vulkan. APP_METAL names those programs ("all": each one but WindowServer,
  # "": none). Vulkan is the Pi's GPU where our driver is installed, else the CPU (APP_VULKAN=cpu asks for that).
  ICONS=()
  # The file /opt/idroid/app-metal does the same without a change here.
  [ -f /opt/idroid/app-metal ] && APP_METAL=$(cat /opt/idroid/app-metal)
  [ -f /opt/idroid/app-vulkan ] && APP_VULKAN=$(cat /opt/idroid/app-vulkan)  # "cpu" or "gpu"
  APP_METAL=${APP_METAL-${SOFT_METAL-iconservicesagent}}
  HOST=/opt/idroid/gpu/bin/gpu-host; HOST_ENV=(LP_NUM_THREADS=2 VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json); VULKAN=cpu
  if [ "${APP_VULKAN:-gpu}" = gpu ] && [ -x /opt/idroid/gpu-host ] && [ -f /opt/idroid/libvulkan_broadcom.so ] && [ -c /dev/udmabuf ]; then
    HOST=/opt/idroid/gpu-host; HOST_ENV=(VK_ICD_FILENAMES=/opt/idroid/v3dv.json M2V_SMALL_FLOOR=1); VULKAN=gpu
    # one shared block of memory may be larger than the 64 MB the kernel allows by default
    echo 1024 > /sys/module/udmabuf/parameters/size_limit_mb 2>/dev/null || true
  fi
  # The applications' Metal driver describes pipelines with buffers of unknown contents too (Weather's sky); once for each new bundle.
  GUEST=/opt/idroid/root/System/Library/Extensions/reims-graphics.bundle/Contents/MacOS/reims-graphics
  if [ -f /opt/idroid/patch-guest-bundle.py ] && [ "$GUEST" -nt /opt/idroid/.guest-bundle-done ]; then
    if python3 /opt/idroid/patch-guest-bundle.py "$GUEST" "$GUEST.new"; then
      cmp -s "$GUEST" "$GUEST.new" && rm -f "$GUEST.new" || { chmod 644 "$GUEST.new"; mv "$GUEST.new" "$GUEST"; }
    fi
    touch /opt/idroid/.guest-bundle-done
  fi
  if [ -n "$APP_METAL" ] && [ -x "$HOST" ] && [ -d /opt/idroid/root/System/Library/Extensions/reims-graphics.bundle ]; then
    # When it loses the GPU it ends and is started again; the programs that drew with it end too, and macOS starts its own again
    # What it has translated and compiled is kept here: a system service has no HOME, and without one each start does it all again
    mkdir -p /opt/idroid/app-cache
    # with the file keep-shaders there, the driver keeps what each compile gets (for work on the compiler)
    [ -e /opt/idroid/keep-shaders ] && mkdir -p /opt/idroid/app-cache/keep && HOST_ENV+=(V3DV_KEEP=/opt/idroid/app-cache/keep)
    env HOME=/opt/idroid/app-cache MESA_SHADER_CACHE_DIR=/opt/idroid/app-cache "${HOST_ENV[@]}" RVG_EXIT_WHEN_LOST=1 REIMS_VGPU_LOG=warn setsid nice -n 5 bash -c '
      for n in $(seq 1 50); do rm -f /tmp/idroid-gpu.sock; "$0" --surface-ram 64 /tmp/idroid-gpu.sock; echo "gpu-host ended ($?), start $n"; sleep 0.3; done
    ' "$HOST" </dev/null >/opt/idroid/gpu-host.log 2>&1 &
    echo $! > /opt/idroid/gpu-host.pid
    for i in $(seq 1 20); do [ -S /tmp/idroid-gpu.sock ] && break; sleep 0.5; done
    if [ -S /tmp/idroid-gpu.sock ]; then
      ICONS=(--gpu /tmp/idroid-gpu.sock)
      if [ "$APP_METAL" = all ]; then ICONS+=(--gpu-not WindowServer); else for n in $APP_METAL; do ICONS+=(--gpu-only "$n"); done; fi
      echo "applications' Metal: $APP_METAL, on the $VULKAN"
    else echo "applications' Metal: gpu-host did not start, see gpu-host.log. Folder icons stay empty"; fi
  fi

  # macOS keeps the icons it made, empty ones too: when the way they are made changes, it has to make them again
  MADE_BY="v3d;$VULKAN=$APP_METAL;5"
  if [ "$(cat /opt/idroid/icons.made-by 2>/dev/null)" != "$MADE_BY" ]; then
    rm -rf /opt/idroid/root/Library/Caches/com.apple.iconservices.store
    find /opt/idroid/root/private/var/folders -maxdepth 4 -type d -name com.apple.iconservices -path '*/C/*' -exec rm -rf {} + 2>/dev/null || true
    echo "$MADE_BY" > /opt/idroid/icons.made-by; echo "icons: will be made again"
  fi

  rm -f /opt/idroid/root/private/tmp/idroid-settled
  # The file settled says: the login is over. That is when the GPU program has its shaders, the Dock has run for 5 s and the
  # processor had two calm seconds, or 40 s without. Not earlier: macOS empties /private/tmp at its start, and the file went with it.
  setsid bash -c 'calm=0; warm=0
    busy() { read -r _ a b c d _ < /proc/stat; sleep 1; read -r _ e f g h _ < /proc/stat; echo $((100 * (e+f+g-a-b-c) / (e+f+g+h-a-b-c-d+1))); }
    for n in $(seq 1 170); do b=$(busy)
      [ $warm = 1 ] || { grep -aq "^warmed " "$0" && warm=1; } # the log is new at each start
      d=$(pgrep -x Dock | head -1); [ -n "$d" ] && d=$(ps -o etimes= -p "$d")
      if [ $warm = 1 ] && [ "${d:-0}" -ge 5 ] && [ "$b" -lt 70 ]; then calm=$((calm + 1)); else calm=0; fi
      { [ $calm -ge 2 ] || { [ $warm = 1 ] && [ "${d:-0}" -ge 40 ]; }; } && break
    done; echo "settled after $n s"; touch "$1"' \
    /opt/idroid/malum_gpud.log /opt/idroid/root/private/tmp/idroid-settled </dev/null >/opt/idroid/settled.log 2>&1 &

  # Video: HEVC is decoded by the Pi 5's own decoder (moving wallpaper, screen saver, QuickTime Player, Photos, Safari).
  # HEVC=0 leaves it to macOS, on the CPU. The program is started again when it ends; without it macOS decodes by itself.
  VIDEO=()
  if [ "${HEVC:-1}" != 0 ] && [ -x /opt/idroid/video-link ] && [ -c /dev/video19 ] && grep -aq -- --hevc-decoder /usr/local/bin/ikernel; then
    setsid bash -c 'for n in $(seq 1 50); do /opt/idroid/video-link /opt/idroid/avc.sock; echo "video-link ended ($?), start $n"; sleep 1; done' \
      </dev/null >/opt/idroid/video-link.log 2>&1 &
    VIDEO=(--hevc-decoder); echo "video: HEVC by the Pi's decoder"
  fi

  setsid /usr/local/bin/ikernel \
    --root /opt/idroid/root \
    --v3d \
    ${VIDEO[@]+"${VIDEO[@]}"} \
    ${ICONS[@]+"${ICONS[@]}"} \
    --panel "$SCREEN" \
    --panel-port 27042 \
    ${NET[@]+"${NET[@]}"} \
    --refresh "$REFRESH" \
    /sbin/launchd \
    </dev/null >/opt/idroid/ikernel.log 2>&1 &
  echo $! > /opt/idroid/ikernel.pid
  echo "Started GPU_MODE=v3d ($SCREEN, desktop on the Pi's GPU)"
else
  VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json setsid /opt/idroid/gpu/bin/gpu-host --surface-ram 512 /tmp/idroid-gpu.sock \
    </dev/null >/opt/idroid/gpu-host.log 2>&1 &
  echo $! > /opt/idroid/gpu-host.pid

  for i in $(seq 1 30); do
    [ -S /tmp/idroid-gpu.sock ] && break
    sleep 0.5
  done

  setsid python3 /opt/idroid/mac-web-panel.py \
    --panel-host 127.0.0.1 --panel-port 27042 \
    --listen-host 0.0.0.0 --listen-port 8081 \
    </dev/null >/opt/idroid/web-panel.log 2>&1 &
  echo $! > /opt/idroid/web-panel.pid

  V3D_FLAG="--gpu-not Terminal"
  if [ "$GPU_MODE" = "hybrid" ]; then
    V3D_FLAG="--v3d -e MALUM_METAL_APP=1"
  fi

  setsid /usr/local/bin/ikernel \
    --root /opt/idroid/root \
    --gpu /tmp/idroid-gpu.sock \
    $V3D_FLAG \
    --panel "$SCREEN" \
    --panel-port 27042 \
    ${NET[@]+"${NET[@]}"} \
    --refresh 30 \
    /sbin/launchd \
    </dev/null >/opt/idroid/ikernel.log 2>&1 &
  echo $! > /opt/idroid/ikernel.pid
  echo "Started GPU_MODE=$GPU_MODE ($SCREEN, hardware V3D + CPU llvmpipe fallback)"
fi
